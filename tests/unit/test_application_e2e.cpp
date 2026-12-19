#include <doctest.h>

#ifdef SILO_HAVE_FFMPEG

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "media/library_store.hpp"
#include "media/player_session.hpp"
#include "media/redact.hpp"
#include "media/sources_model.hpp"
#include "media/state_worker.hpp"
#include "../support/scripted_media_io.hpp"
#include "../support/scripted_pipeline.hpp"
#include "../support/virtual_clock.hpp"
#include "platform/application.hpp"
#include "platform/playback_evidence.hpp"
#include "platform/shell_runtime.hpp"

#ifndef SILO_FIXTURE_DIR
#define SILO_FIXTURE_DIR "tests/fixtures"
#endif

// The complete viewing loop, rehearsed headlessly through the SAME objects
// production runs: the real platform::Application over the real
// media::PlayerSession and player::PlaybackCore, the real media::LibraryStore
// behind the real media::StateWorker, and the real platform::PlaybackEvidence.
// Only the two things a host cannot provide are doubles: the media producer
// (testsupport::ScriptedMediaIo) and the TV firmware
// (testsupport::ScriptedPipeline).
//
// Frames are driven in src/main.cpp order (session tick -> periodic checkpoint
// -> terminal teardown -> evidence -> state pump -> Application::step), so every
// fact the application decides from here is the fact it decides from on the TV.
// Keys enter through Application::submit (the debug API path) and
// Application::enqueue (the physical remote path): one FIFO, one order.

using namespace std::chrono_literals;
using nlohmann::json;

namespace {

using platform::AppCommand;
using platform::Application;
using platform::ShellRuntime;
using platform::WindowState;
using testsupport::ScriptedMediaIo;
using testsupport::ScriptedPipeline;
using testsupport::ScriptedPipelineBehavior;
using testsupport::VirtualClock;

// One frame of the loop: 100 ms of media time, 1 ms of chrome time. The chrome
// clock stays slow so the HUD's 3 s idle hide is a deliberate transition in the
// rehearsal, not a side effect of how many frames a position took.
constexpr int64_t kFrameNs = 100'000'000LL;
constexpr std::chrono::milliseconds kChromeStep{1};
// The scripted producer keeps serving until this position; no test plays near
// it, and it sits above every seeded checkpoint so a resume start is real
// media and not a past-the-end clip.
constexpr int64_t kClipEndNs = 4 * 60 * 60'000'000'000LL;
constexpr int64_t kClipDurationNs = 2 * 60 * 60'000'000'000LL; // 2 h

// The exported video plane a device reports once Wayland exported the window.
const WindowState kReady{true, "win-rehearsal"};

std::string fixture(const char* name) { return std::string(SILO_FIXTURE_DIR) + "/" + name; }

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("silo-app-e2e-" + std::to_string(::getpid()) + "-" + std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string sub(const std::string& name) const { return (path / name).string(); }
};

media::StateDirectory directoryUnder(const TempDir& dir, bool durable) {
    media::StateDirectory directory;
    if (durable) {
        directory.path = dir.sub("state");
        directory.durable = true;
        std::error_code ec;
        std::filesystem::create_directories(directory.path, ec);
    } else {
        // Session-only: no path, so nothing can be read or written.
        directory.error = "no durable state directory";
    }
    return directory;
}

// The probe inventory the producer publishes: one video and one audio track and
// a known duration, so the route plan is the real one.
std::shared_ptr<player::OpenedMedia> scriptedInventory() {
    auto inventory = std::make_shared<player::OpenedMedia>();
    player::StreamInfo video;
    video.index = 0;
    video.kind = player::StreamKind::Video;
    video.codecName = "h264";
    video.width = 1280;
    video.height = 720;
    video.fpsRate = 24;
    video.fpsScale = 1;
    player::StreamInfo audio;
    audio.index = 1;
    audio.kind = player::StreamKind::Audio;
    audio.codecName = "aac";
    audio.channels = 2;
    audio.sampleRate = 48000;
    inventory->streams = {video, audio};
    inventory->durationNs = kClipDurationNs;
    return inventory;
}

// A file that carries two audio tracks and one ASS subtitle track: what a
// chooser has to be built from.
std::shared_ptr<player::OpenedMedia> trackedInventory() {
    auto inventory = scriptedInventory();
    // The programme track the route picks (AC-3 outranks AAC), then the one the
    // viewer has to choose by hand.
    player::StreamInfo english;
    english.index = 1;
    english.kind = player::StreamKind::Audio;
    english.codecName = "ac3";
    english.channels = 2;
    english.sampleRate = 48000;
    english.language = "eng";
    english.defaultTrack = true;
    player::StreamInfo french;
    french.index = 2;
    french.kind = player::StreamKind::Audio;
    french.codecName = "aac";
    french.channels = 6;
    french.sampleRate = 48000;
    french.language = "fra";
    player::StreamInfo subtitle;
    subtitle.index = 3;
    subtitle.kind = player::StreamKind::Subtitle;
    subtitle.codecName = "ass";
    subtitle.language = "eng";
    subtitle.forced = true;
    inventory->streams = {inventory->streams.front(), english, french, subtitle};
    return inventory;
}

// The real remux's shape: the preferred FLAC programme track has no route and
// a supported AAC alternate exists, so the probe owes an audio choice.
std::shared_ptr<player::OpenedMedia> flacWithAlternateInventory() {
    auto inventory = scriptedInventory();
    player::StreamInfo flac;
    flac.index = 1;
    flac.kind = player::StreamKind::Audio;
    flac.codecName = "flac";
    flac.channels = 6;
    flac.sampleRate = 48000;
    flac.language = "eng";
    flac.defaultTrack = true;
    player::StreamInfo aac;
    aac.index = 2;
    aac.kind = player::StreamKind::Audio;
    aac.codecName = "aac";
    aac.channels = 2;
    aac.sampleRate = 48000;
    aac.language = "fra";
    inventory->streams = {inventory->streams.front(), flac, aac};
    return inventory;
}

// The same file with no alternate at all: nothing this TV decodes is on it.
std::shared_ptr<player::OpenedMedia> flacOnlyInventory() {
    auto inventory = scriptedInventory();
    player::StreamInfo flac;
    flac.index = 1;
    flac.kind = player::StreamKind::Audio;
    flac.codecName = "flac";
    flac.channels = 6;
    flac.sampleRate = 48000;
    flac.language = "eng";
    flac.defaultTrack = true;
    inventory->streams = {inventory->streams.front(), flac};
    return inventory;
}

json parseJson(const std::string& text) {
    REQUIRE_FALSE(text.empty());
    return json::parse(text);
}

// The production viewing loop over the real objects. Members are declared in
// construction order; `app_` is last so the application that captures `this`
// dies before the attempt it drives.
class Rehearsal {
public:
    // The production firmware double: LOADCOMPLETED owns the initial Play,
    // PLAYING arrives from inside Play() (the production ordering), an accepted
    // packet presents, and ENDOFSTREAM settles the request it was raised for.
    static ScriptedPipelineBehavior defaultBehavior() {
        ScriptedPipelineBehavior behavior;
        behavior.inlineLoadCompleted = 1;
        behavior.playingBeforePlayReturns = true;
        behavior.framePerAcceptedVideo = true;
        behavior.inlineEndOfStreams = 1;
        return behavior;
    }

    // `durable` false models a session-only state directory: every mutation
    // still applies in memory and nothing is read or written. `behavior` scripts
    // the firmware: with PLAYING withheld the attempt is accepted-but-unproven.
    explicit Rehearsal(std::vector<std::string> uris, bool durable = true,
                       ScriptedPipelineBehavior behavior = defaultBehavior())
        : worker_(directoryUnder(dir_, durable)), behavior_(behavior) {
        io_.inventory = scriptedInventory();
        ++submitted_;
        worker_.load();
        app_ = std::make_unique<Application>(
            std::make_unique<ShellRuntime>(ui::FrameTime{}, writeSources(uris)), binding());
        // Home is the landing route; this rehearsal drives the source list, so
        // walk to it once here and every scenario starts where it used to.
        key(ui::RemoteKey::Up);
        frame();
        key(ui::RemoteKey::Right);
        frame();
        key(ui::RemoteKey::Enter);
        frame();
        key(ui::RemoteKey::Down);
        frame();
        REQUIRE(route() == "sources");
    }

    Application& app() { return *app_; }
    ScriptedMediaIo& io() { return io_; }
    const media::PlayerSession* session() const { return session_.get(); }
    // One media teardown per attempt: the attempt's cancel + close are requested
    // once, and a second stop never touches the producer again.
    int teardowns() const { return io_.closes; }
    int producerOpens() const { return io_.opens; }
    // Stop requests the Application itself made (the binding's stop).
    int applicationStops() const { return applicationStops_; }
    // The start position and audio stream each accepted attempt was admitted
    // with: the viewer's answers, exactly as the binding received them.
    const std::vector<std::int64_t>& startRequests() const { return startRequests_; }
    const std::vector<int>& startAudioRequests() const { return startAudioRequests_; }
    // The refusal text the attempt published when it ended on its own.
    const std::string& probeRefusal() const { return probeRefusal_; }
    int attemptsOpened() const { return nextAttempt_ - 1; }
    bool stateErrorEmpty() const { return lastStateError_.empty(); }
    bool lastStateWasDurable() const { return lastStateDurable_; }
    std::string statePath(const std::string& name) const {
        return dir_.sub("state/" + name);
    }

    // ---- frames ----

    // One frame of src/main.cpp's loop.
    void frame(int64_t playbackNs = kFrameNs) {
        clock_.advance(playbackNs);
        now_ += kChromeStep;
        // What the firmware would raise at this instant, before the core samples
        // its evidence for the frame.
        if (pipeline_) pipeline_->deliverDue();
        serveMedia();
        if (session_) {
            session_->tick(clock_.nowNs());
            // Periodic checkpoint: 15 s of verified advancing playback.
            persistProgress(/*force=*/false);
            const media::SessionSnapshot snap = session_->snapshot();
            if (snap.hasPosition && snap.positionVerified)
                lastVerifiedPositionNs_ = snap.positionNs;
            if (snap.terminalReason != player::TerminalReason::None) {
                lastTerminalReason_ = snap.terminalReason;
                lastTerminalError_ = snap.error;
            }
            if (snap.phase == media::SessionPhase::Terminal) {
                switch (snap.outcome) {
                    case media::SessionOutcome::NaturalEnd:
                        endSession(media::SessionOutcome::NaturalEnd, "Finished");
                        break;
                    case media::SessionOutcome::Cancelled:
                        endSession(media::SessionOutcome::Cancelled, "Cancelled");
                        break;
                    case media::SessionOutcome::UserStop:
                        endSession(media::SessionOutcome::UserStop, "Stopped");
                        break;
                    default:
                        endSession(media::SessionOutcome::Failed, failureStatus(snap));
                        break;
                }
            }
            // The published evidence is this frame's observation; the terminal
            // publication already happened in the teardown above.
            if (session_) publishEvidence();
        }
        pumpState();
        app_->step(now_, kReady);
    }

    // The viewer line for an attempt that ended on its own: an attempt that
    // never showed a frame could not start, and every audio track this TV
    // refuses is named with the fact that no alternative exists.
    static std::string failureStatus(const media::SessionSnapshot& snap) {
        const std::string reason =
            platform::Application::audioRefusalText(snap.error, snap.audioCandidates);
        return (snap.firstFrameSeen ? std::string("Playback failed: ")
                                    : std::string("Cannot play: ")) +
               reason;
    }

    template <typename Pred>
    void runUntil(Pred done, const char* what, int maxFrames = 4000) {
        for (int i = 0; i < maxFrames; ++i) {
            if (done()) return;
            frame();
        }
        // The deadline names what the loop last observed, so a failure here is
        // a fact about the attempt and not just a missing state.
        REQUIRE_MESSAGE(done(), "the loop never reached " << what << " (last: " << lastFacts()
                                                          << ")");
    }

    static std::string factsOf(const media::SessionSnapshot& snap) {
        std::string out = "phase " + std::to_string(static_cast<int>(snap.phase)) + ", outcome " +
                          std::to_string(static_cast<int>(snap.outcome)) + ", position " +
                          std::to_string(snap.positionNs) +
                          (snap.positionVerified ? " verified" : "");
        out += ", requested " + std::to_string(snap.requestedPositionNs);
        out += ", landing " + std::string(snap.hasLanding ? "observed" : "pending");
        out += ", firstFrame " + std::string(snap.firstFrameSeen ? "observed" : "pending");
        if (!snap.error.empty()) out += ", error '" + snap.error + "'";
        return out;
    }

    // The attempt's facts as the loop last observed them.
    std::string lastFacts() const {
        if (session_) return factsOf(session_->snapshot());
        if (lastTerminal_.empty())
            return std::string("no attempt, route ") + app_->snapshot().state.route;
        return "no attempt, route " + app_->snapshot().state.route + " (ended: " + lastTerminal_ +
               ")";
    }

    void frames(int count) {
        for (int i = 0; i < count; ++i) frame();
    }

    // ---- input: the two admission paths main.cpp binds ----

    // The debug API path: an AppCommand through Application::submit.
    std::uint64_t key(ui::RemoteKey k) {
        const platform::CommandAck ack = app_->submit({AppCommand::Kind::Key, k, {}});
        REQUIRE_MESSAGE(ack.accepted, ack.error);
        return ack.id;
    }

    // The physical remote path: the same FIFO, no AppCommand.
    void remote(ui::RemoteKey k) { REQUIRE(app_->enqueue(k)); }

    // ---- the flow ----

    // Enter on the focused Sources card, then the frames the attempt needs to
    // reach observed playback at a verified position.
    void openAndPlay() {
        key(ui::RemoteKey::Enter);
        runUntil([this] { return playing() && session_->snapshot().firstFrameSeen; },
                 "observed playback");
        runUntil([this] { return session_->snapshot().positionVerified; },
                 "a verified position");
    }

    void playUntil(std::int64_t positionNs) {
        runUntil(
            [this, positionNs] {
                return session_ && session_->snapshot().positionVerified &&
                       session_->snapshot().positionNs >= positionNs;
            },
            "the requested observed position");
    }

    // The transport's play button, from wherever the chrome left focus: a seek
    // that has no verified position drops the timeline and lands on the row.
    void focusPlay() {
        // Walk up to the timeline, then down past skip-back to Play.
        for (int i = 0; i < 10 && focus() != "player-hud-track"; ++i) {
            key(ui::RemoteKey::Up);
            frame();
        }
        REQUIRE(focus() == "player-hud-track");
        for (int i = 0; i < 4 && focus() != "player-hud-play"; ++i) {
            key(ui::RemoteKey::Down);
            frame();
        }
        REQUIRE(focus() == "player-hud-play");
    }

    // The HUD's transport: Enter on the focused play button.
    void togglePause() { key(ui::RemoteKey::Enter); }

    // Up past the transport controls onto the timeline, arm the explicit
    // scrub preview, step Right once and commit with OK: exactly one seek.
    void seekForward() {
        for (int i = 0; i < 10 && focus() != "player-hud-track"; ++i) {
            key(ui::RemoteKey::Up);
            frame();
        }
        REQUIRE(focus() == "player-hud-track");
        key(ui::RemoteKey::Enter); // arm preview
        frame();
        key(ui::RemoteKey::Right); // local preview target only
        frame();
        key(ui::RemoteKey::Enter); // commit one seek
    }

    // Back while the chrome is up hides it.
    void dismissChrome() {
        key(ui::RemoteKey::Back);
        frame();
    }

    // Back with the chrome hidden leaves playback.
    void leavePlayback() {
        dismissChrome();
        key(ui::RemoteKey::Back);
        frame();
    }

    // The producer reaches its watermark: no more packets, honest EOF.
    void endOfMedia() {
        if (ended_ || !io_.selection.has_value()) return;
        ended_ = true;
        io_.publishEndOfInput(io_.lastSequence());
    }

    // Waits for the state worker to commit what the frame thread enqueued: in
    // production this happens on the frames after the write finished.
    void settleState() {
        for (int i = 0; i < 4000 && settled_ < submitted_; ++i) {
            pumpState();
            if (settled_ >= submitted_) break;
            std::this_thread::sleep_for(1ms);
        }
        pumpState();
    }

    // ---- scripted firmware callbacks ----

    // A decoder error, due at this instant: the attempt fails on its own
    // evidence instead of waiting out a timeout.
    void failPipeline(const char* text) {
        REQUIRE(pipeline_ != nullptr);
        pipeline_->schedule({clock_.nowNs(), 1, player::CallbackEvent::StrError, 0, text});
    }
    // The genuine PLAYING callback, delivered `delayNs` from now. It belongs to
    // the Load registration current when it is scheduled, so it must be
    // scheduled after the attempt's Load.
    void playAfter(int64_t delayNs) {
        REQUIRE(pipeline_ != nullptr);
        pipeline_->schedule({clock_.nowNs() + delayNs, 1, player::CallbackEvent::Playing, 0, ""});
    }
    bool loadCompleted() const {
        return session_ && session_->snapshot().loadCompleted;
    }

    // A checkpoint a previous session already committed for this resource.
    void seedCheckpoint(const std::string& id, std::int64_t positionNs,
                        media::IdentityStrength strength = media::IdentityStrength::Verified) {
        ++progressRevision_;
        ++submitted_;
        media::ProgressUpdate update;
        update.id = id;
        update.sourceUri = "seeded";
        update.identityStrength = strength;
        update.positionNs = positionNs;
        update.durationNs = kClipDurationNs;
        update.revision = progressRevision_;
        update.observedAtMs = clock_.nowMs();
        worker_.checkpoint(std::move(update));
        settleState();
    }

    // ---- observed facts ----

    media::SessionPhase sessionPhase() const {
        return session_ ? session_->snapshot().phase : media::SessionPhase::Idle;
    }
    bool playing() const { return sessionPhase() == media::SessionPhase::Playing; }
    std::int64_t observedNs() const { return session_ ? session_->snapshot().positionNs : 0; }
    const std::string& route() const { return app_->snapshot().state.route; }
    const std::string& focus() const { return app_->snapshot().state.focusedElement; }
    std::string playerJson() const { return app_->snapshot().state.player; }
    // The checkpoint the committed library would offer for `id`, -1 when none.
    std::int64_t storedCheckpoint(const std::string& id) const {
        if (!library_) return -1;
        const std::optional<media::Checkpoint> checkpoint = library_->checkpoint(id);
        return checkpoint ? checkpoint->positionNs : -1;
    }
    const media::LibraryEntry* storedEntry(const std::string& id) const {
        return library_ ? library_->find(id) : nullptr;
    }
    std::size_t storedEntries() const { return library_ ? library_->size() : 0; }

private:
    // The Sources list a device boots with: one registered, playable source per
    // URI, persisted where ShellRuntime loads it from.
    std::string writeSources(const std::vector<std::string>& uris) const {
        return writeSourcesFile(dir_, uris);
    }

    static std::string writeSourcesFile(const TempDir& dir,
                                        const std::vector<std::string>& uris) {
        const std::string path = dir.sub("sources.json");
        media::SourcesModel model;
        for (const std::string& uri : uris) {
            std::string error;
            REQUIRE_MESSAGE(model.add(uri, error), error);
        }
        std::string error;
        REQUIRE_MESSAGE(model.save(path).status == media::StoreStatus::Ok, error);
        return path;
    }

    // The device binding of the platform-neutral application: the media attempt
    // stays in this class exactly as it stays in src/main.cpp.
    platform::PlayerBinding binding() {
        platform::PlayerBinding binding;
        binding.open = [this](const std::string& uri, const std::string& windowId,
                              std::string& error) -> platform::PlayerBinding::OpenState {
            media::SessionConfig config;
            config.attemptId = nextAttempt_++;
            // The face the subtitle worker registers: the built-in default is the
            // path the IPK installs, which is not where the test fixtures live.
            config.subtitleFontPath = fixture("DejaVuSans.ttf");
            // The probe publishes its inventory and waits: the start position is
            // the viewer's answer, never an assumption.
            config.awaitStartDecision = true;
            auto pipeline = std::make_unique<ScriptedPipeline>(clock_, behavior_);
            pipeline_ = pipeline.get();
            session_ = std::make_unique<media::PlayerSession>(io_, std::move(pipeline), config);
            media::PlaybackRequest request;
            request.source.uri = uri;
            request.windowId = windowId;
            if (session_->open(request, error)) {
                sessionUri_ = uri;
                lastCheckpointPositionNs_ = 0;
                lastTerminalReason_ = player::TerminalReason::None;
                lastTerminalError_.clear();
                lastVerifiedPositionNs_.reset();
                attemptIdentity_.clear(); // captured from this attempt's probe
                attemptIdentityStrength_ = media::IdentityStrength::Unknown;
                probeRefusal_.clear();
                servedSeeks_ = io_.seeks;
                preparesAtOpen_ = io_.prepares;
                serving_ = false;
                ended_ = false;
                return platform::PlayerBinding::OpenState::Probing;
            }
            endSession(media::SessionOutcome::Failed, "Cannot play: " + error);
            return platform::PlayerBinding::OpenState::Failed;
        };
        binding.poll = [this](std::string& error) {
            if (!session_) {
                error = probeRefusal_.empty() ? std::string("no probing attempt") : probeRefusal_;
                return platform::PlayerBinding::OpenState::Failed;
            }
            const media::SessionSnapshot snap = session_->snapshot();
            switch (snap.phase) {
                case media::SessionPhase::AwaitingStartDecision:
                    return platform::PlayerBinding::OpenState::AwaitingStartDecision;
                case media::SessionPhase::Terminal:
                    error = snap.error.empty() ? std::string("the probe ended") : snap.error;
                    return platform::PlayerBinding::OpenState::Failed;
                default:
                    return platform::PlayerBinding::OpenState::Probing;
            }
        };
        binding.probe = [this] {
            platform::ProbeFacts facts;
            if (!session_) return facts;
            media::IdentityStrength strength = media::IdentityStrength::Unknown;
            std::string digest;
            if (const auto inventory = session_->inventory()) {
                // The choosers' rows are the streams this probe actually read.
                facts.streams = inventory->streams;
                strength = inventory->identityStrength;
                digest = strength == media::IdentityStrength::Verified
                             ? inventory->resourceIdentity
                         : strength == media::IdentityStrength::Uncertain
                             ? inventory->uncertainIdentity
                             : std::string();
            }
            // This attempt's one identity and what it is worth: the digest the
            // probe observed (weak or strong), or the local file's stat identity.
            attemptIdentity_ = media::mediaIdentity(sessionUri_, digest);
            attemptIdentityStrength_ =
                attemptIdentity_.empty() ? media::IdentityStrength::Unknown
                : digest.empty()         ? media::IdentityStrength::Verified
                                         : strength;
            facts.resourceIdentity = attemptIdentity_;
            facts.identityStrength = attemptIdentityStrength_;
            if (session_) {
                const media::SessionSnapshot snap = session_->snapshot();
                facts.audioChoiceRequired = snap.dispositionKnown &&
                                            snap.disposition ==
                                                player::RouteDisposition::AudioChoiceRequired;
            }
            if (const player::ChapterNavigation* chapters = session_->chapters())
                facts.chapters = std::make_shared<const player::ChapterNavigation>(*chapters);
            return facts;
        };
        // The viewer's two answers become one start request on the same demux
        // attempt; the session's own reason names a refused track and keeps the
        // resource open for another choice.
        binding.start = [this](std::int64_t startNs, int audioIndex, std::string& error) {
            if (!session_) {
                error = "no probed attempt";
                return false;
            }
            if (!session_->continueOpen(startNs, audioIndex)) {
                error = session_->snapshot().error;
                if (error.empty()) error = "the session refused the start";
                return false;
            }
            startRequests_.push_back(startNs);
            startAudioRequests_.push_back(audioIndex);
            return true;
        };
        binding.awaitingStart = [this] {
            return session_ && session_->snapshot().phase ==
                                   media::SessionPhase::AwaitingStartDecision;
        };
        binding.pause = [this](std::string&) {
            if (!session_ || !session_->pause()) return false;
            persistProgress(/*force=*/true); // a pause is a checkpoint of its own
            return true;
        };
        binding.resume = [this](std::string&) { return session_ && session_->play(); };
        binding.stop = [this](const std::string&, std::string&) {
            endSession(media::SessionOutcome::UserStop, "Stopped");
            ++applicationStops_;
            return true;
        };
        binding.seekTo = [this](std::int64_t targetNs, std::string&) {
            return session_ && session_->seekToNs(targetNs);
        };
        binding.seekChapter = [this](int index, std::string&) {
            return session_ && session_->seekChapter(index);
        };
        binding.resumeFacts = [this](const std::string&) {
            platform::ResumeFacts facts;
            facts.identity = attemptIdentity_;
            if (facts.identity.empty()) return facts;
            if (const media::LibraryEntry* entry = storedEntry(facts.identity)) {
                facts.identityStrength = entry->identityStrength;
                facts.watched = entry->watched;
                facts.positionNs = entry->positionNs;
            }
            return facts;
        };
        binding.active = [this] { return session_ != nullptr; };
        binding.playingObserved = [this] {
            return session_ && session_->snapshot().playingObserved;
        };
        binding.hudModel = [this]() -> ui::PlayerHudModel {
            ui::PlayerHudModel model;
            // The viewer's label, never the transport value (the signed query).
            model.title = media::displayTitle(sessionUri_);
            if (session_) {
                const media::SessionSnapshot snap = session_->snapshot();
                model.paused = snap.phase == media::SessionPhase::Paused;
                model.buffering = snap.holdReason != player::HoldReason::None;
                if (snap.hasPosition) model.positionNs = snap.positionNs;
                if (snap.durationNs > 0) model.durationNs = snap.durationNs;
            }
            return model;
        };
        binding.holdReason = [this] {
            return session_ ? session_->snapshot().holdReason : player::HoldReason::None;
        };
        binding.terminalReason = [this] { return lastTerminalReason_; };
        binding.terminalError = [this] { return lastTerminalError_; };
        binding.verifiedPosition = [this] -> std::optional<std::int64_t> {
            return lastVerifiedPositionNs_;
        };
        // The attempt's two choosers and the one path a chosen stream takes: the
        // session qualifies it, keeps the track that was playing when it refuses,
        // and its own reason travels back.
        binding.audioSelection = [this] {
            if (!session_) return player::AudioSelectionResult{};
            player::AudioSelectionResult selection = session_->audioSelection();
            // Before any switch the routed track is the one playing, so the menu
            // marks it instead of showing nothing as active.
            if (selection.activeIndex < 0) selection.activeIndex = session_->snapshot().audioStream;
            return selection;
        };
        binding.subtitleSelection = [this] {
            return session_ ? session_->subtitleSelection() : player::SelectionResult{};
        };
        binding.selectAudio = [this](int streamIndex, std::string& error) {
            if (!session_) {
                error = "no playback to switch audio in";
                return false;
            }
            const bool admitted = session_->selectAudio(streamIndex);
            error = session_->audioSelection().reason;
            return admitted;
        };
        binding.selectSubtitle = [this](int streamIndex, std::string& error) {
            if (!session_) {
                error = "no media is open for a subtitle selection";
                return false;
            }
            const bool selected = session_->selectSubtitle(streamIndex);
            error = session_->subtitleSelection().error;
            return selected;
        };
        binding.disableSubtitles = [this](std::string& error) {
            if (!session_) return true; // nothing open, nothing showing
            const bool off = session_->disableSubtitles();
            error = session_->subtitleSelection().error;
            return off;
        };
        binding.evidence = [this] { return sessionPlayerJson_; };
        return binding;
    }

    // The ONLY teardown path (src/main.cpp endSession): resolve the cleanup,
    // freeze the terminal record, then destroy the attempt.
    void endSession(media::SessionOutcome reason, const std::string& status) {
        if (!session_) return;
        pipeline_ = nullptr; // the attempt's adapter dies with the session
        const bool naturalEnd = reason == media::SessionOutcome::NaturalEnd;
        const std::string uri = sessionUri_;
        std::string stopError;
        const bool stopped = session_->stop(stopError, reason);
        // The terminal facts are read from the still-owned attempt: stop()
        // resolved the cleanup and the adapter keeps its final counters.
        const media::SessionSnapshot terminal = session_->snapshot();
        const player::RoutePlan terminalRoute = session_->route();
        const player::PipelineStats terminalStats = session_->pipelineStats();
        lastTerminal_ = factsOf(terminal) + " [generation " +
                        std::to_string(terminalStats.generation) + ", segment " +
                        std::to_string(terminal.segment) + ", playingCallbacks " +
                        std::to_string(terminalStats.playingCallbacks) + ", loaded " +
                        (terminalStats.loaded ? "y" : "n") + ", playAccepted " +
                        (terminalStats.playAccepted ? "y" : "n") + "]";
        saveProgress(terminal, naturalEnd && stopped, uri);
        // Retained for the application's poll on the frames after the teardown:
        // the attempt's own reason, never "no probing attempt".
        if (reason == media::SessionOutcome::Failed)
            probeRefusal_ =
                platform::Application::audioRefusalText(terminal.error, terminal.audioCandidates);
        publishEvidence(terminal, terminalRoute, terminalStats);
        session_.reset();
        sessionUri_.clear();
        attemptIdentity_.clear();
        attemptIdentityStrength_ = media::IdentityStrength::Unknown;
        if (!stopped) app_->setSourceStatus("Stop failed: " + stopError);
        else app_->setSourceStatus(status);
    }

    void persistProgress(bool force) {
        if (!session_) return;
        const media::SessionSnapshot snap = session_->snapshot();
        if (!snap.hasPosition || !snap.positionVerified) return;
        if (!force && snap.positionNs - lastCheckpointPositionNs_ < 15'000'000'000LL) return;
        lastCheckpointPositionNs_ = snap.positionNs;
        saveProgress(snap, false, sessionUri_);
    }

    // Persistence goes through the state worker: observed progress only, keyed
    // by the attempt's own identity, retired by a confirmed end.
    void saveProgress(const media::SessionSnapshot& snap, bool naturalEnd,
                      const std::string& uri) {
        if (attemptIdentity_.empty() ||
            attemptIdentityStrength_ == media::IdentityStrength::Unknown)
            return;
        const std::string& id = attemptIdentity_;
        const bool refillFailure =
            !naturalEnd && snap.terminalReason == player::TerminalReason::RefillTimeout;
        const bool retire =
            !refillFailure &&
            Application::shouldRetireProgress(snap.positionNs, snap.durationNs, naturalEnd) &&
            (naturalEnd || (snap.hasPosition && snap.positionVerified));
        if (!retire && !(snap.hasPosition && snap.positionVerified)) return;
        // A weak identity may offer a resume point but never retire one.
        if (retire && attemptIdentityStrength_ != media::IdentityStrength::Verified) return;
        ++progressRevision_;
        ++submitted_;
        if (retire) {
            media::CompletionUpdate update;
            update.id = id;
            update.sourceUri = media::redactUri(uri);
            update.identityStrength = attemptIdentityStrength_;
            update.durationNs = snap.durationNs;
            update.revision = progressRevision_;
            update.completedAtMs = clock_.nowMs();
            worker_.complete(std::move(update));
        } else {
            media::ProgressUpdate update;
            update.id = id;
            update.sourceUri = media::redactUri(uri);
            update.identityStrength = attemptIdentityStrength_;
            update.positionNs = snap.positionNs;
            update.durationNs = snap.durationNs;
            update.revision = progressRevision_;
            update.observedAtMs = clock_.nowMs();
            worker_.checkpoint(std::move(update));
        }
    }

    void publishEvidence() {
        if (!session_) return;
        publishEvidence(session_->snapshot(), session_->route(), session_->pipelineStats());
    }

    void publishEvidence(const media::SessionSnapshot& snap, const player::RoutePlan& route,
                         const player::PipelineStats& stats) {
        evidenceDiag_.mode = "production";
        evidenceDiag_.snapshotSeq = ++evidenceSeq_;
        evidenceDiag_.identityStrength =
            attemptIdentityStrength_ == media::IdentityStrength::Unknown
                ? std::nullopt
                : std::optional<media::IdentityStrength>(attemptIdentityStrength_);
        // The audio switch transaction as this attempt observed it.
        evidenceDiag_.audioSelection =
            session_ ? std::optional<player::AudioSelectionResult>(session_->audioSelection())
                     : std::nullopt;
        if (stats.loads > 0 || snap.holdReason != player::HoldReason::None)
            evidenceDiag_.hold = platform::playbackHoldFromSession(snap, clock_.nowNs());
        else
            evidenceDiag_.hold.reset();
        evidence_.observe(snap, route, stats);
        sessionPlayerJson_ = evidence_.json(evidenceDiag_);
    }

    // Drains committed state results without blocking the frame thread; the
    // mirror only moves to a state a result committed.
    void pumpState() {
        while (auto result = worker_.poll()) {
            ++settled_;
            if (result->library) library_ = std::move(result->library);
            // SessionOnly is an honest outcome, not a failure: it says the
            // change is in memory with nothing durable behind it.
            if (!result->error.empty() && result->outcome != media::StateOutcome::Applied &&
                result->outcome != media::StateOutcome::Ignored &&
                result->outcome != media::StateOutcome::SessionOnly)
                lastStateError_ = result->error;
            // Only an Applied outcome is both committed and on disk; a
            // session-only one says so in its own name (Astra H6).
            if (result->outcome == media::StateOutcome::Applied) lastStateDurable_ = true;
            if (result->outcome == media::StateOutcome::SessionOnly) lastStateDurable_ = false;
        }
    }

    // The producer's handoff: one interleaved video + audio packet per frame
    // from the segment THIS attempt prepared, then from wherever each seek moves
    // it. A selection left over from a previous attempt is not this attempt's
    // media, so nothing is served before this attempt prepared a segment.
    void serveMedia() {
        if (!session_ || ended_) return;
        if (!serving_) {
            if (io_.prepares == preparesAtOpen_) return;
            serving_ = true;
            servedSeeks_ = io_.seeks;
            nextPtsNs_ = io_.selection->startNs;
        }
        if (io_.seeks != servedSeeks_) {
            servedSeeks_ = io_.seeks;
            nextPtsNs_ = session_->snapshot().requestedPositionNs;
        }
        if (nextPtsNs_ >= kClipEndNs) return;
        io_.pushVideo(io_.selection->video, nextPtsNs_);
        if (io_.selection->audio >= 0) io_.pushAudio(io_.selection->audio, nextPtsNs_);
        nextPtsNs_ += kFrameNs;
    }

    TempDir dir_;
    VirtualClock clock_;
    ScriptedMediaIo io_;
    // The firmware double: LOADCOMPLETED owns the initial Play, PLAYING arrives
    // from inside Play() (the production ordering), an accepted packet presents,
    // and ENDOFSTREAM settles the request it was raised for.
    ScriptedPipelineBehavior behavior_;
    media::StateWorker worker_;
    ScriptedPipeline* pipeline_ = nullptr;
    std::shared_ptr<const media::LibraryStore> library_;
    platform::PlaybackEvidence evidence_;
    platform::EvidenceDiagnostics evidenceDiag_;
    std::string sessionPlayerJson_ = "{}";
    std::unique_ptr<media::PlayerSession> session_;
    std::string sessionUri_;
    std::string attemptIdentity_;
    media::IdentityStrength attemptIdentityStrength_ = media::IdentityStrength::Unknown;
    std::uint64_t nextAttempt_ = 1;
    std::int64_t lastCheckpointPositionNs_ = 0;
    std::uint64_t progressRevision_ = 0;
    std::uint64_t evidenceSeq_ = 0;
    int applicationStops_ = 0;
    std::vector<std::int64_t> startRequests_;
    std::vector<int> startAudioRequests_;
    std::string probeRefusal_;
    player::TerminalReason lastTerminalReason_ = player::TerminalReason::None;
    std::string lastTerminalError_;
    std::optional<std::int64_t> lastVerifiedPositionNs_;
    // Producer script state.
    bool serving_ = false;
    bool ended_ = false;
    int preparesAtOpen_ = 0;
    int servedSeeks_ = 0;
    std::int64_t nextPtsNs_ = 0;
    // State worker accounting: every submitted request gets one result.
    int submitted_ = 0;
    int settled_ = 0;
    std::string lastStateError_;
    std::string lastTerminal_;
    bool lastStateDurable_ = false;
    ui::FrameTime now_{};
    std::unique_ptr<Application> app_;
};

} // namespace

TEST_CASE("end to end: open play pause seek resume back reopen") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    constexpr std::int64_t declaredDuration = 40'000'000'000LL;
    REQUIRE_FALSE(identity.empty());
    Rehearsal rehearsal({uri});
    // This scenario observes a real finish in its scripted media timeline.
    // Keep the shared 2 h default for scenarios simulating early/partial EOF.
    rehearsal.io().inventory->durationNs = declaredDuration;

    // open -> play: the Sources card opens the resource through the real
    // session, which probes, waits for the start decision and starts at zero.
    rehearsal.openAndPlay();
    CHECK(rehearsal.producerOpens() == 1);
    CHECK(rehearsal.attemptsOpened() == 1);
    CHECK(rehearsal.startRequests() == std::vector<std::int64_t>{0});
    REQUIRE(rehearsal.app().hud() != nullptr);
    CHECK(rehearsal.route() == "player");

    // play -> pause: the pause commits a checkpoint of the observed position.
    rehearsal.playUntil(20'000'000'000LL);
    rehearsal.togglePause();
    rehearsal.runUntil([&] { return rehearsal.sessionPhase() == media::SessionPhase::Paused; },
                       "a paused attempt");
    const std::int64_t pausedNs = rehearsal.observedNs();
    REQUIRE(pausedNs >= 20'000'000'000LL);
    rehearsal.settleState();
    CHECK(rehearsal.storedCheckpoint(identity) == pausedNs);

    // pause -> seek: the HUD's timeline step is the ordinary seek path; the
    // requested target is not the observed position until media lands on it.
    rehearsal.seekForward();
    rehearsal.runUntil([&] { return rehearsal.session()->snapshot().requestedPositionNs > pausedNs; },
                       "the requested seek target");
    // The pre-seek sample is no longer checkpoint eligible. A landing must be
    // observed on the new segment, and then playback must advance past it.
    CHECK(rehearsal.session()->snapshot().requestedPositionNs >= pausedNs + 10'000'000'000LL);
    CHECK_FALSE(rehearsal.session()->snapshot().hasPosition);

    // seek -> resume: an accepted resume is readiness, playback is the observed
    // transport that follows it.
    rehearsal.focusPlay();
    rehearsal.togglePause();
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "resumed playback");
    const auto landing = rehearsal.session()->snapshot();
    REQUIRE(landing.hasLanding);
    CHECK(landing.landingTargetNs == landing.requestedPositionNs);
    CHECK(landing.hasObservedPosition);
    CHECK(landing.observedPositionNs == landing.landingNs);
    CHECK(landing.landingNs > pausedNs);
    CHECK_FALSE(landing.positionVerified);
    rehearsal.playUntil(landing.landingNs + kFrameNs);
    const std::int64_t resumedNs = rehearsal.observedNs();
    CHECK(resumedNs > landing.landingNs);

    // Back: the chrome first, playback second. One media teardown, not two.
    rehearsal.dismissChrome();
    REQUIRE(rehearsal.session() != nullptr);
    CHECK_FALSE(rehearsal.app().snapshot().state.ui.hudVisible);
    CHECK(rehearsal.teardowns() == 0);
    rehearsal.key(ui::RemoteKey::Back);
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the attempt teardown");
    CHECK(rehearsal.teardowns() == 1);
    CHECK(rehearsal.applicationStops() == 1);
    CHECK(rehearsal.route() == "sources");
    // This attempt's terminal record is retained and answerable.
    const json retained = parseJson(rehearsal.playerJson());
    CHECK(retained["session"]["attempt"] == 1);
    CHECK(retained["session"]["phase"] == "terminal");
    CHECK(retained["session"]["outcome"] == "userStop");
    CHECK(retained["session"]["cleanup"] == "succeeded");
    // The attempt's resume facts do not survive it: /state describes the list
    // underneath, not an offer that no longer exists.
    CHECK_FALSE(rehearsal.app().snapshot().state.resume.decision.has_value());
    CHECK_FALSE(rehearsal.app().snapshot().state.resume.offeredPositionNs.has_value());

    // reopen: the checkpoint the pause committed is offered, never applied.
    rehearsal.settleState();
    const std::int64_t storedNs = rehearsal.storedCheckpoint(identity);
    REQUIRE(storedNs >= Application::kResumeOfferMinNs);
    CHECK(std::filesystem::exists(rehearsal.statePath("library.json")));
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the resume offer");
    CHECK(rehearsal.producerOpens() == 2);
    CHECK(rehearsal.app().resumePrompt()->positionNs() == storedNs);
    CHECK(rehearsal.app().snapshot().state.resume.identityKnown);
    REQUIRE(rehearsal.app().snapshot().state.resume.decision.has_value());
    CHECK(*rehearsal.app().snapshot().state.resume.decision == "pending");
    // Nothing started while the offer is on screen.
    CHECK(rehearsal.startRequests().size() == 1);

    // Accept the committed checkpoint: the request is that position, on the
    // demux attempt the probe already opened.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "playback from the checkpoint");
    REQUIRE(rehearsal.startRequests().size() == 2);
    CHECK(rehearsal.startRequests().back() == storedNs);
    CHECK(rehearsal.io().selection.has_value());
    CHECK(rehearsal.io().selection->startNs == storedNs);
    REQUIRE(rehearsal.app().snapshot().state.resume.decision.has_value());
    CHECK(*rehearsal.app().snapshot().state.resume.decision == "resume");

    // A settled EOF before the declared end could be a partial download. First
    // observe actual forward playback to the final frame of this timeline.
    rehearsal.playUntil(declaredDuration - kFrameNs);
    rehearsal.endOfMedia();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the natural end");
    CHECK(rehearsal.teardowns() == 2);
    CHECK(rehearsal.route() == "sources");
    const json finished = parseJson(rehearsal.playerJson());
    CHECK(finished["session"]["attempt"] == 2);
    CHECK(finished["session"]["outcome"] == "naturalEnd");
    CHECK(finished["session"]["cleanup"] == "succeeded");
    CHECK(finished["session"]["positionVerified"] == true);
    CHECK(finished["session"]["positionNs"].get<std::int64_t>() >= declaredDuration - kFrameNs);
    rehearsal.settleState();
    CHECK(rehearsal.storedCheckpoint(identity) == -1);

    // reopen at zero: a finished item is never offered a position again.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "playback from zero");
    CHECK(rehearsal.app().resumePrompt() == nullptr);
    CHECK(rehearsal.attemptsOpened() == 3);
    CHECK(rehearsal.startRequests().back() == 0);
    CHECK(rehearsal.io().selection->startNs == 0);
    CHECK(rehearsal.observedNs() < 10'000'000'000LL);
}

TEST_CASE("end to end: accepted checkpoint is offered and verified") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    Rehearsal rehearsal({uri});
    rehearsal.openAndPlay();
    rehearsal.playUntil(25'000'000'000LL);
    rehearsal.togglePause();
    rehearsal.runUntil([&] { return rehearsal.sessionPhase() == media::SessionPhase::Paused; },
                       "a paused attempt");
    rehearsal.settleState();
    const std::int64_t committedNs = rehearsal.storedCheckpoint(identity);
    REQUIRE(committedNs >= Application::kResumeOfferMinNs);
    // The physical remote leaving playback: the same FIFO as the debug API.
    rehearsal.dismissChrome();
    rehearsal.remote(ui::RemoteKey::Back);
    rehearsal.frame();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the attempt teardown");
    rehearsal.settleState();
    const std::int64_t storedNs = rehearsal.storedCheckpoint(identity);
    REQUIRE(storedNs >= committedNs);

    // The offer names the checkpoint the library committed, not a guess.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the resume offer");
    CHECK(rehearsal.app().resumePrompt()->positionNs() == storedNs);
    REQUIRE(rehearsal.app().snapshot().state.resume.offeredPositionNs.has_value());
    CHECK(*rehearsal.app().snapshot().state.resume.offeredPositionNs == storedNs);
    CHECK(rehearsal.startRequests().size() == 1); // nothing started yet

    // Accepting it requests exactly that position and starts there.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] {
        return rehearsal.session() != nullptr &&
               rehearsal.session()->snapshot().requestedPositionNs == storedNs;
    }, "the requested resume position");
    CHECK(rehearsal.startRequests().back() == storedNs);
    CHECK(rehearsal.io().selection->startNs == storedNs);
    // The requested position is not the observed one: the media that lands
    // after it is what verifies the resume.
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "playback from the checkpoint");
    rehearsal.runUntil([&] { return rehearsal.session()->snapshot().positionVerified; },
                       "a verified resume position");
    if (rehearsal.session()->snapshot().hasLanding)
        CHECK(rehearsal.session()->snapshot().landingTargetNs == storedNs);
    CHECK(rehearsal.observedNs() >= storedNs);
}

TEST_CASE("end to end: start over begins at zero") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    Rehearsal rehearsal({uri});
    // A previous session's checkpoint, keyed by the identity the probe proves.
    const std::int64_t seededNs = 41 * 60'000'000'000LL + 12'000'000'000LL;
    rehearsal.seedCheckpoint(identity, seededNs);
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the resume offer");
    REQUIRE(rehearsal.app().resumePrompt() != nullptr);
    CHECK(rehearsal.app().resumePrompt()->positionNs() == seededNs);
    CHECK(rehearsal.startRequests().empty());

    // Down to "Start over", Enter: the request is zero, not the checkpoint.
    rehearsal.key(ui::RemoteKey::Down);
    rehearsal.frame();
    REQUIRE(rehearsal.app().resumePrompt() != nullptr);
    CHECK(rehearsal.app().resumePrompt()->focusedId() == ui::ResumePrompt::kStartOverId);
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "playback from zero");
    CHECK(rehearsal.startRequests().back() == 0);
    CHECK(rehearsal.io().selection->startNs == 0);
    REQUIRE(rehearsal.app().snapshot().state.resume.decision.has_value());
    CHECK(*rehearsal.app().snapshot().state.resume.decision == "startOver");
    CHECK(rehearsal.observedNs() < 10'000'000'000LL);
}

TEST_CASE("end to end: exactly one stop per attempt across transitions") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);

    SUBCASE("probing") {
        Rehearsal rehearsal({uri});
        rehearsal.key(ui::RemoteKey::Enter);
        rehearsal.frame(); // open() admits the probe
        REQUIRE(rehearsal.session() != nullptr);
        REQUIRE(rehearsal.attemptsOpened() == 1);
        CHECK(rehearsal.sessionPhase() == media::SessionPhase::Opening);
        // Each physical Back dismisses one visible layer (probing chrome, then
        // any chrome the probe published) and leaves exactly one teardown; a
        // late probe answer can never revive an abandoned attempt.
        REQUIRE(rehearsal.app().hud() != nullptr);
        CHECK(rehearsal.app().hud()->visible());
        rehearsal.key(ui::RemoteKey::Back);
        rehearsal.frame();
        CHECK(rehearsal.teardowns() == 0);
        for (int i = 0; i < 4 && rehearsal.session() != nullptr; ++i) {
            rehearsal.key(ui::RemoteKey::Back);
            rehearsal.frame();
        }
        CHECK(rehearsal.session() == nullptr);
        CHECK(rehearsal.teardowns() == 1);
        CHECK(rehearsal.producerOpens() == 1);
        CHECK(rehearsal.route() == "sources");
        CHECK(rehearsal.app().hud() == nullptr);
        CHECK_FALSE(rehearsal.app().snapshot().playerOwnsSurface);
        rehearsal.frames(5);
        CHECK(rehearsal.producerOpens() == 1);
        CHECK(rehearsal.attemptsOpened() == 1);
        CHECK(rehearsal.teardowns() == 1);
    }

    SUBCASE("resume prompt") {
        Rehearsal rehearsal({uri});
        rehearsal.seedCheckpoint(identity, 30 * 60'000'000'000LL);
        // Enter on the offer resumes: one attempt, one teardown, no extra stop.
        rehearsal.key(ui::RemoteKey::Enter);
        rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                           "the resume offer");
        rehearsal.key(ui::RemoteKey::Enter);
        rehearsal.runUntil([&] { return rehearsal.playing(); }, "playback from the checkpoint");
        REQUIRE(*rehearsal.app().snapshot().state.resume.decision == "resume");
        rehearsal.leavePlayback();
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the teardown");
        CHECK(rehearsal.teardowns() == 1);
        CHECK(rehearsal.attemptsOpened() == 1);
        // The resume decision belonged to the attempt that just ended: /state
        // describes the list underneath, not an offer nothing is deciding.
        CHECK_FALSE(rehearsal.app().snapshot().state.resume.decision.has_value());
        CHECK_FALSE(rehearsal.app().snapshot().state.resume.offeredPositionNs.has_value());

        // Back on the offer is Cancel: the attempt is abandoned, never started.
        rehearsal.key(ui::RemoteKey::Enter);
        rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                           "the second offer");
        REQUIRE(rehearsal.app().snapshot().state.resume.decision.has_value());
        CHECK(*rehearsal.app().snapshot().state.resume.decision == "pending");
        rehearsal.key(ui::RemoteKey::Back);
        rehearsal.frame();
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the cancel teardown");
        CHECK(rehearsal.teardowns() == 2);
        CHECK(rehearsal.attemptsOpened() == 2);
        CHECK(rehearsal.startRequests().size() == 1); // the cancel never started
        CHECK(rehearsal.route() == "sources");
        CHECK(rehearsal.app().resumePrompt() == nullptr);
        // Cancel is a decision about the attempt that was being decided, not a
        // fact about the list it returned to.
        CHECK_FALSE(rehearsal.app().snapshot().state.resume.decision.has_value());
    }

    SUBCASE("HUD dismissal") {
        Rehearsal rehearsal({uri});
        rehearsal.openAndPlay();
        rehearsal.dismissChrome();
        // The chrome closed, playback did not: no stop, still playing.
        CHECK_FALSE(rehearsal.app().snapshot().state.ui.hudVisible);
        CHECK(rehearsal.playing());
        CHECK(rehearsal.teardowns() == 0);
        CHECK(rehearsal.applicationStops() == 0);
        // A key while hidden reveals the chrome again instead of leaving.
        rehearsal.key(ui::RemoteKey::Enter);
        rehearsal.frame();
        CHECK(rehearsal.app().snapshot().state.ui.hudVisible);
        CHECK(rehearsal.teardowns() == 0);
        // Back with the chrome hidden is the one leave: exactly one stop.
        rehearsal.key(ui::RemoteKey::Back);
        rehearsal.frame();
        rehearsal.key(ui::RemoteKey::Back);
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the leave");
        CHECK(rehearsal.teardowns() == 1);
        CHECK(rehearsal.applicationStops() == 1);
        CHECK(rehearsal.route() == "sources");
    }

    SUBCASE("EOS") {
        Rehearsal rehearsal({uri});
        rehearsal.openAndPlay();
        rehearsal.playUntil(5'000'000'000LL);
        rehearsal.endOfMedia();
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the natural end");
        // The attempt ended by itself: the frame loop's single teardown path
        // stopped the producer once and the application never stopped it again.
        CHECK(rehearsal.teardowns() == 1);
        CHECK(rehearsal.applicationStops() == 0);
        CHECK(rehearsal.attemptsOpened() == 1);
        CHECK(rehearsal.route() == "sources");
        CHECK_FALSE(rehearsal.app().snapshot().playerOwnsSurface);
        const json terminal = parseJson(rehearsal.playerJson());
        CHECK(terminal["session"]["outcome"] == "naturalEnd");
        CHECK(terminal["session"]["cleanup"] == "succeeded");
    }

    SUBCASE("return to Sources") {
        Rehearsal rehearsal({uri});
        rehearsal.openAndPlay();
        rehearsal.leavePlayback();
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the teardown");
        REQUIRE(rehearsal.teardowns() == 1);
        REQUIRE(rehearsal.route() == "sources");
        // Returning to the list stops nothing: the finished attempt's single
        // teardown is the only one, and a new card opens exactly one new attempt
        // with a teardown of its own.
        rehearsal.frames(5);
        CHECK(rehearsal.teardowns() == 1);
        CHECK(rehearsal.applicationStops() == 1);
        rehearsal.openAndPlay();
        CHECK(rehearsal.producerOpens() == 2);
        CHECK(rehearsal.attemptsOpened() == 2);
        CHECK(rehearsal.teardowns() == 1);
        rehearsal.leavePlayback();
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the second teardown");
        CHECK(rehearsal.teardowns() == 2);
        CHECK(rehearsal.applicationStops() == 2);
    }

}

TEST_CASE("end to end: stale completion cannot reopen") {
    const std::string uri = fixture("spike-long-aac.mkv");
    Rehearsal rehearsal({uri});
    rehearsal.openAndPlay();
    rehearsal.playUntil(3'000'000'000LL);
    // The chrome is hidden, so the next Back leaves playback. Both keys were
    // admitted while the player owned the input: the Enter behind the Back must
    // not be applied to the list the attempt returns to.
    rehearsal.dismissChrome();
    const std::uint64_t leaving = rehearsal.key(ui::RemoteKey::Back);
    const std::uint64_t staleEnter = rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the teardown");
    CHECK(rehearsal.app().completion(leaving).state ==
          platform::CommandResult::State::Applied);
    CHECK(rehearsal.app().completion(staleEnter).state ==
          platform::CommandResult::State::Cancelled);
    CHECK(rehearsal.app().completion(staleEnter).error == "route changed");
    CHECK(rehearsal.teardowns() == 1);
    CHECK(rehearsal.producerOpens() == 1);
    CHECK(rehearsal.attemptsOpened() == 1);
    CHECK(rehearsal.route() == "sources");
    // The finished attempt's record still answers, and nothing reopened.
    rehearsal.frames(5);
    CHECK(rehearsal.producerOpens() == 1);
    CHECK(parseJson(rehearsal.playerJson())["session"]["attempt"] == 1);

    // A burst admitted against a live attempt cannot outlive it either: the
    // natural end tears the attempt down and the tail of the burst reaches the
    // list only as cancelled commands.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "the second attempt");
    REQUIRE(rehearsal.attemptsOpened() == 2);
    std::vector<std::uint64_t> burst;
    for (int i = 0; i < 40; ++i) burst.push_back(rehearsal.key(ui::RemoteKey::Enter));
    rehearsal.endOfMedia();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the second natural end");
    rehearsal.frames(10);
    CHECK(rehearsal.teardowns() == 2);
    CHECK(rehearsal.producerOpens() == 2);
    CHECK(rehearsal.attemptsOpened() == 2);
    CHECK(rehearsal.route() == "sources");
    CHECK(parseJson(rehearsal.playerJson())["session"]["attempt"] == 2);
}

TEST_CASE("end to end: focus returns to the originating card") {
    const std::string first = fixture("spike-long-aac.mkv");
    const std::string second = fixture("spike-clear.mkv");
    Rehearsal rehearsal({first, second});
    // Move off the first card, then open the second: focus travels with the
    // viewer, not with the route.
    rehearsal.key(ui::RemoteKey::Down);
    rehearsal.frame();
    REQUIRE(rehearsal.focus() == "source-1");
    rehearsal.openAndPlay();
    // The player owns the input: the list underneath is not navigated.
    CHECK(rehearsal.route() == "player");
    rehearsal.leavePlayback();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the teardown");
    CHECK(rehearsal.route() == "sources");
    CHECK(rehearsal.focus() == "source-1");
    CHECK(rehearsal.app().hud() == nullptr);

    // The same holds when the attempt ends on its own.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "the second attempt");
    CHECK(rehearsal.io().lastResource == second);
    rehearsal.endOfMedia();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the natural end");
    CHECK(rehearsal.route() == "sources");
    CHECK(rehearsal.focus() == "source-1");
}

TEST_CASE("end to end: the choosers reach the session and report back") {
    const std::string uri = fixture("spike-long-aac.mkv");
    Rehearsal rehearsal({uri});
    // A file that carries two audio tracks and one ASS subtitle track, and a
    // producer that acknowledges the switch it was asked for.
    rehearsal.io().inventory = trackedInventory();
    rehearsal.io().publishSelectCompleted = true;
    rehearsal.openAndPlay();
    REQUIRE(rehearsal.app().hud() != nullptr);
    // The transport row offers both choosers because the probe read both kinds,
    // and the state lists the HUD's own elements instead of the list underneath.
    CHECK(rehearsal.app().hud()->focusedId() == "player-hud-play");
    CHECK(rehearsal.app().snapshot().state.ui.hudMenu == "none");
    bool sawAudio = false, sawSubtitles = false, sawSource = false;
    for (const debugapi::Element& e : rehearsal.app().snapshot().state.elements) {
        if (e.id == "player-hud-audio") sawAudio = true;
        if (e.id == "player-hud-subtitles") sawSubtitles = true;
        if (e.id.rfind("source-", 0) == 0) sawSource = true;
    }
    CHECK(sawAudio);
    CHECK(sawSubtitles);
    CHECK_FALSE(sawSource);

    // Right past skip-forward onto Audio, Enter: the menu shows the streams
    // the probe published.
    rehearsal.key(ui::RemoteKey::Right);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Right);
    rehearsal.frame();
    REQUIRE(rehearsal.app().hud()->focusedId() == "player-hud-audio");
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    REQUIRE(rehearsal.app().snapshot().state.ui.hudMenu == "audio");
    const auto rowText = [&rehearsal](const std::string& id) -> std::string {
        for (const debugapi::Element& e : rehearsal.app().snapshot().state.elements)
            if (e.id == id) return e.text;
        return {};
    };
    CHECK(rowText("track-row-0") == "* eng (default) - AC3 2 channels");
    CHECK(rowText("track-row-1") == "fra - AAC 6 channels");

    // Down to the second audio track and Enter: the switch reaches the session,
    // which proves it against the producer's acknowledgement and target audio.
    rehearsal.key(ui::RemoteKey::Down);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil(
        [&] {
            return rehearsal.session() != nullptr &&
                   rehearsal.session()->audioSelection().state ==
                       player::AudioSelectionState::Applied;
        },
        "the audio switch to be proven");
    CHECK(rehearsal.session()->audioSelection().requestedIndex == 2);
    CHECK(rehearsal.session()->audioSelection().activeIndex == 2);
    const json switched = parseJson(rehearsal.playerJson());
    CHECK(switched["tracks"]["audio"]["requested"] == 2);
    CHECK(switched["tracks"]["audio"]["active"] == 2);
    CHECK(switched["tracks"]["audio"]["state"] == "applied");
    CHECK(switched["tracks"]["audio"]["reason"] == nullptr);
    // The HUD was told: the second row is the one marked as playing.
    REQUIRE(rehearsal.app().hud()->focusedId() == "player-hud-audio");
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    REQUIRE(rehearsal.app().snapshot().state.ui.hudMenu == "audio");
    CHECK(rowText("track-row-0") == "eng (default) - AC3 2 channels");
    CHECK(rowText("track-row-1") == "* fra - AAC 6 channels");

    // Right onto Subtitles, Enter, then down past Off to the file's own track:
    // the session selects it on its own revision and /state publishes it.
    rehearsal.key(ui::RemoteKey::Back);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Right);
    rehearsal.frame();
    REQUIRE(rehearsal.app().hud()->focusedId() == "player-hud-subtitles");
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    REQUIRE(rehearsal.app().snapshot().state.ui.hudMenu == "subtitles");
    CHECK(rowText("track-row-0") == "* " + std::string(ui::TrackMenu::kOffLabel));
    CHECK(rowText("track-row-1") == "eng - Forced - ass");
    rehearsal.key(ui::RemoteKey::Down);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil(
        [&] {
            return rehearsal.session() != nullptr &&
                   rehearsal.session()->subtitleSelection().applied == 3 &&
                   parseJson(rehearsal.playerJson())["tracks"]["subtitles"]["selected"] == 3;
        },
        "the subtitle selection to reach the session and the state");
    // The backend is the subtitle worker's own fact, published beside the
    // selection rather than inferred from the stream's name here.
    CHECK_FALSE(parseJson(rehearsal.playerJson())["tracks"]["subtitles"]["revision"] == 0);

    // Turning subtitles off clears the selection: the session is told, and the
    // state stops naming a stream instead of keeping the last one.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    REQUIRE(rehearsal.app().snapshot().state.ui.hudMenu == "subtitles");
    rehearsal.key(ui::RemoteKey::Up);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil(
        [&] {
            return rehearsal.session() != nullptr &&
                   rehearsal.session()->subtitleSelection().requested == -1 &&
                   parseJson(rehearsal.playerJson())["tracks"]["subtitles"]["selected"] ==
                       nullptr;
        },
        "subtitles off");
    CHECK(rehearsal.session()->subtitleSelection().applied < 0);
}

TEST_CASE("a switch never produces a user stop or retires the checkpoint") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    Rehearsal rehearsal({uri});
    rehearsal.io().inventory = trackedInventory();
    rehearsal.openAndPlay();
    rehearsal.playUntil(25'000'000'000LL);
    // A pause commits a checkpoint of the observed position: the last verified
    // point the attempt has before the switch.
    rehearsal.togglePause();
    rehearsal.runUntil([&] { return rehearsal.sessionPhase() == media::SessionPhase::Paused; },
                       "a paused attempt");
    rehearsal.settleState();
    const std::int64_t checkpointBefore = rehearsal.storedCheckpoint(identity);
    REQUIRE(checkpointBefore >= Application::kResumeOfferMinNs);
    // Back into playback, so the switch happens while the viewer is watching.
    rehearsal.togglePause();
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "resumed playback");
    const int teardowns = rehearsal.teardowns();
    const int opens = rehearsal.producerOpens();

    // Right past skip-forward onto Audio, Enter, down to the second track,
    // Enter: the switch the viewer asked for.
    rehearsal.key(ui::RemoteKey::Right);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Right);
    rehearsal.frame();
    REQUIRE(rehearsal.app().hud()->focusedId() == "player-hud-audio");
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    REQUIRE(rehearsal.app().snapshot().state.ui.hudMenu == "audio");
    rehearsal.key(ui::RemoteKey::Down);
    rehearsal.frame();
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.frame();
    // The reload is an internal transition: the viewer is told the audio is
    // changing while the evidence is owed.
    CHECK(rehearsal.app().sourceStatus() == "Switching audio…");
    rehearsal.runUntil(
        [&] {
            return rehearsal.session() != nullptr &&
                   rehearsal.session()->audioSelection().state ==
                       player::AudioSelectionState::Applied;
        },
        "the audio switch to be proven");
    CHECK(rehearsal.app().sourceStatus() == "Audio switched");

    // Nothing about the attempt moved except the track: one media attempt, one
    // media teardown, playback still up and no navigation back to Sources.
    CHECK(rehearsal.sessionPhase() == media::SessionPhase::Playing);
    CHECK(rehearsal.session()->snapshot().outcome == media::SessionOutcome::None);
    CHECK(rehearsal.teardowns() == teardowns);
    CHECK(rehearsal.applicationStops() == 0);
    CHECK(rehearsal.producerOpens() == opens);
    CHECK(rehearsal.route() == "player");
    CHECK(rehearsal.session()->audioSelection().activeIndex == 2);
    // The checkpoint the pause committed is still resumable: a switch never
    // retires the viewer's progress.
    rehearsal.settleState();
    CHECK(rehearsal.storedCheckpoint(identity) >= checkpointBefore);
    const json switched = parseJson(rehearsal.playerJson());
    CHECK(switched["tracks"]["audio"]["requested"] == 2);
    CHECK(switched["tracks"]["audio"]["active"] == 2);
    CHECK(switched["tracks"]["audio"]["state"] == "applied");
    CHECK(switched["tracks"]["audio"]["reason"] == nullptr);
}

TEST_CASE("end to end: an unknown identity never resumes") {
    // A network resource proves no identity at the probe, so nothing durable may
    // be read or written for it, even when the store holds a row keyed by the
    // delivery URI.
    const std::string uri = "http://127.0.0.1:9/e2e-signed.mkv?token=secret";
    Rehearsal rehearsal({uri});
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "playback of an unknown resource");
    CHECK(rehearsal.app().resumePrompt() == nullptr);
    CHECK_FALSE(rehearsal.app().snapshot().state.resume.identityKnown);
    CHECK(rehearsal.app().snapshot().state.resume.identityStrength == "unknown");
    CHECK_FALSE(rehearsal.app().snapshot().state.resume.offeredPositionNs.has_value());
    // The request was zero: the stored row was never applied through the URI.
    CHECK(rehearsal.startRequests().back() == 0);
    CHECK(rehearsal.io().selection->startNs == 0);
    // And nothing durable was written for it: a resource that proved no identity
    // has no row to write, and the URI is not a durable identity either.
    rehearsal.settleState();
    CHECK(rehearsal.stateErrorEmpty());
    CHECK(rehearsal.storedEntries() == 0);
}

// The product bug this wave fixes: a server that sends no validator left the
// attempt with no identity at all, so nothing was remembered, no offer
// appeared and the viewer was told nothing. Weak evidence now supports an
// explicitly uncertain offer -- and still never becomes a verified identity.
TEST_CASE("end to end: a link without a validator still offers resume, marked uncertain") {
    const std::string uri = "http://127.0.0.1:9/e2e-no-validator.mkv?token=s3cr3t";
    const std::string digest = "a1b2c3d4-length-only-digest";
    const std::int64_t seededNs = 11 * 60'000'000'000LL + 56 * 1'000'000'000LL;
    Rehearsal rehearsal({uri});
    // The probe observed the locator and the total length, no strong validator.
    rehearsal.io().inventory->identityStrength = media::IdentityStrength::Uncertain;
    rehearsal.io().inventory->uncertainIdentity = digest;
    rehearsal.seedCheckpoint(digest, seededNs, media::IdentityStrength::Uncertain);

    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the uncertain resume offer");
    // The offer is real and names the remembered position.
    CHECK(rehearsal.app().resumePrompt()->positionNs() == seededNs);
    const debugapi::ResumeState& resume = rehearsal.app().snapshot().state.resume;
    CHECK(resume.identityKnown);
    CHECK(resume.identityStrength == "uncertain");
    REQUIRE(resume.offeredPositionNs.has_value());
    CHECK(*resume.offeredPositionNs == seededNs);
    REQUIRE(resume.decision.has_value());
    CHECK(*resume.decision == "pending");
    // The screen says in words what the evidence cannot prove.
    const ui::Element* answer =
        ui::findElement(rehearsal.app().resumePrompt()->root(), ui::ResumePrompt::kResumeId);
    REQUIRE(answer != nullptr);
    CHECK(answer->text.find("not be verified") != std::string::npos);
    CHECK(rehearsal.startRequests().empty()); // nothing started yet

    // Accepting it starts at the remembered position on this same attempt.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.playing(); },
                       "playback from the uncertain checkpoint");
    CHECK(rehearsal.startRequests().back() == seededNs);
    REQUIRE(rehearsal.io().selection.has_value());
    CHECK(rehearsal.io().selection->startNs == seededNs);
    rehearsal.runUntil(
        [&] {
            return rehearsal.session() != nullptr &&
                   rehearsal.session()->snapshot().positionVerified;
        },
        "a verified position on the uncertain link");
    // The attempt's record keeps the strength: nothing here reads as verified.
    CHECK(parseJson(rehearsal.playerJson())["session"]["identityStrength"] == "uncertain");

    // A confirmed end on a weak identity does not retire the resume point and
    // never claims the viewer finished the film.
    rehearsal.endOfMedia();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the natural end");
    rehearsal.settleState();
    REQUIRE(rehearsal.storedEntry(digest) != nullptr);
    CHECK_FALSE(rehearsal.storedEntry(digest)->watched);
    CHECK(rehearsal.storedEntry(digest)->identityStrength == media::IdentityStrength::Uncertain);
    CHECK(rehearsal.storedCheckpoint(digest) >= seededNs);
    CHECK(rehearsal.stateErrorEmpty());

    // The stored identity is the digest and nothing else: no locator, no query.
    CHECK(rehearsal.storedEntry(digest)->id == digest);
    // And the file records which evidence the identity is worth, with the
    // credential redacted out of the delivery path beside it.
    std::ifstream in(rehearsal.statePath("library.json"));
    const std::string stored{std::istreambuf_iterator<char>(in),
                             std::istreambuf_iterator<char>()};
    REQUIRE_FALSE(stored.empty());
    CHECK(stored.find("\"identityStrength\": \"uncertain\"") != std::string::npos);
    CHECK(stored.find(digest) != std::string::npos);
    CHECK(stored.find("s3cr3t") == std::string::npos);
}

TEST_CASE("end to end: a verified link is still offered as verified") {
    // The control for the uncertain case: a strong validator keeps the plain
    // answer, so the wording is a fact about the evidence and not a blanket
    // warning.
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    REQUIRE_FALSE(identity.empty());
    Rehearsal rehearsal({uri});
    const std::int64_t seededNs = 11 * 60'000'000'000LL + 56 * 1'000'000'000LL;
    rehearsal.seedCheckpoint(identity, seededNs);
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the verified resume offer");
    CHECK(rehearsal.app().snapshot().state.resume.identityStrength == "verified");
    const ui::Element* answer =
        ui::findElement(rehearsal.app().resumePrompt()->root(), ui::ResumePrompt::kResumeId);
    REQUIRE(answer != nullptr);
    CHECK(answer->text == "Resume from 11:56");
    CHECK(rehearsal.storedEntry(identity)->identityStrength == media::IdentityStrength::Verified);
}

TEST_CASE("end to end: a session-only store never claims durability") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    {
        Rehearsal rehearsal({uri}, /*durable=*/false);
        rehearsal.openAndPlay();
        rehearsal.playUntil(20'000'000'000LL);
        rehearsal.togglePause();
        rehearsal.runUntil(
            [&] { return rehearsal.sessionPhase() == media::SessionPhase::Paused; },
            "a paused attempt");
        rehearsal.settleState();
        const std::int64_t pausedNs = rehearsal.observedNs();
        // The mutation applied in memory and reported that nothing durable backs
        // it, with no failure invented for the caller.
        CHECK(rehearsal.stateErrorEmpty());
        CHECK_FALSE(rehearsal.lastStateWasDurable());
        CHECK(rehearsal.storedCheckpoint(identity) == pausedNs);
        CHECK_FALSE(std::filesystem::exists(rehearsal.statePath("library.json")));
        // A session-only store still serves the running session: the checkpoint
        // is offered on reopen, and the offer is not a durability claim.
        rehearsal.leavePlayback();
        rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the teardown");
        rehearsal.settleState();
        const std::int64_t storedNs = rehearsal.storedCheckpoint(identity);
        REQUIRE(storedNs >= Application::kResumeOfferMinNs);
        rehearsal.key(ui::RemoteKey::Enter);
        rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                           "the resume offer");
        CHECK(rehearsal.app().resumePrompt()->positionNs() == storedNs);
    }
    // Nothing survived the process: a session-only store has nothing to offer a
    // later run.
    Rehearsal restarted({uri}, /*durable=*/false);
    restarted.settleState();
    CHECK(restarted.storedCheckpoint(identity) == -1);
    restarted.key(ui::RemoteKey::Enter);
    restarted.runUntil([&] { return restarted.playing(); }, "playback on a later run");
    CHECK(restarted.app().resumePrompt() == nullptr);
    CHECK(restarted.startRequests().back() == 0);
}


// Astra H10 through the whole loop: a resume whose picture lands while the
// transport was never observed is a preroll observation, so the failed attempt
// leaves the previous checkpoint and the watched state exactly as they were.
TEST_CASE("end to end: a resume that never plays leaves the checkpoint and watched state alone") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    // The firmware accepts Play and never reports PLAYING, but frames arrive:
    // the shape that let a 37.9 s resume of a 40 s clip look watched.
    ScriptedPipelineBehavior quiet = Rehearsal::defaultBehavior();
    quiet.playingBeforePlayReturns = false;
    Rehearsal rehearsal({uri}, true, quiet);
    // A checkpoint past 95% of the 2 h clip: retirement would fire if the
    // landing were ever treated as a verified position.
    const std::int64_t seededNs = 6870'000'000'000LL;
    rehearsal.seedCheckpoint(identity, seededNs);
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the resume offer");
    REQUIRE(rehearsal.app().resumePrompt()->positionNs() == seededNs);
    rehearsal.key(ui::RemoteKey::Enter); // accept the resume
    rehearsal.runUntil(
        [&] {
            return rehearsal.session() != nullptr &&
                   rehearsal.session()->snapshot().hasLanding;
        },
        "a landing frame");
    REQUIRE(rehearsal.startRequests().back() == seededNs);
    // The landing is observed at a near-end position, and the attempt is not
    // playing: nothing here may be persisted.
    CHECK_FALSE(rehearsal.playing());
    CHECK_FALSE(rehearsal.session()->snapshot().positionVerified);
    CHECK_FALSE(rehearsal.session()->snapshot().hasPosition);
    CHECK(rehearsal.session()->snapshot().landingNs >= seededNs);

    // The resumed segment fails on the firmware's own evidence.
    rehearsal.failPipeline("decoder refused the resumed segment");
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; },
                       "the failed resume teardown");
    rehearsal.settleState();
    // The old checkpoint is untouched and the item is still unwatched.
    CHECK(rehearsal.storedCheckpoint(identity) == seededNs);
    REQUIRE(rehearsal.storedEntry(identity) != nullptr);
    CHECK_FALSE(rehearsal.storedEntry(identity)->watched);
    CHECK(rehearsal.storedEntry(identity)->positionNs == seededNs);
    CHECK(rehearsal.stateErrorEmpty());
}

// The control for the same resume: the genuine PLAYING arrives late, and then
// the very same near-end position is eligible -- it checkpoints and retires.
TEST_CASE("end to end: a late genuine PLAYING makes the near-end resume eligible") {
    const std::string uri = fixture("spike-long-aac.mkv");
    const std::string identity = media::mediaIdentity(uri);
    ScriptedPipelineBehavior quiet = Rehearsal::defaultBehavior();
    quiet.playingBeforePlayReturns = false;
    Rehearsal rehearsal({uri}, true, quiet);
    const std::int64_t seededNs = 6870'000'000'000LL;
    rehearsal.seedCheckpoint(identity, seededNs);
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.app().resumePrompt() != nullptr; },
                       "the resume offer");
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil([&] { return rehearsal.loadCompleted(); }, "the resumed Load");
    // This transport is observed two seconds later.
    rehearsal.playAfter(2'000'000'000LL);
    rehearsal.runUntil([&] { return rehearsal.playing(); }, "the late PLAYING");
    rehearsal.runUntil([&] { return rehearsal.session()->snapshot().positionVerified; },
                       "an eligible resume position");
    CHECK(rehearsal.session()->snapshot().positionNs >= seededNs);

    // Leaving now retires the near-end item: the position a failed resume could
    // not touch is a legitimate retirement once playback was observed.
    rehearsal.leavePlayback();
    rehearsal.runUntil([&] { return rehearsal.session() == nullptr; }, "the attempt teardown");
    rehearsal.settleState();
    REQUIRE(rehearsal.storedEntry(identity) != nullptr);
    CHECK(rehearsal.storedEntry(identity)->watched);
}

// The two start-decision fixes, through the same objects production runs: the
// probe's audio choice is a decision on the open resource, and a file with no
// routable audio names the audio instead of a bare failure.
TEST_CASE("end to end: an audio choice is offered and starts the same open") {
    const std::string uri = fixture("spike-long-aac.mkv");
    Rehearsal rehearsal({uri});
    rehearsal.io().inventory = flacWithAlternateInventory();
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil(
        [&] { return rehearsal.app().snapshot().state.ui.hudMenu == "audio"; },
        "the audio chooser");
    // The attempt is still the probe's open, and nothing has started.
    CHECK(rehearsal.sessionPhase() == media::SessionPhase::AwaitingStartDecision);
    CHECK(rehearsal.startRequests().empty());
    CHECK(rehearsal.producerOpens() == 1);
    // The choosable AAC alternate is the focused row; the FLAC programme track
    // is listed with the route's refusal.
    const debugapi::Element* refused = nullptr;
    const debugapi::Element* alternate = nullptr;
    for (const debugapi::Element& e : rehearsal.app().snapshot().state.elements) {
        if (e.id == "track-row-0") refused = &e;
        if (e.id == "track-row-1") alternate = &e;
    }
    REQUIRE(refused != nullptr);
    REQUIRE(alternate != nullptr);
    CHECK(refused->text.find("no Starfish codec") != std::string::npos);
    CHECK(alternate->text == "fra - AAC 2 channels");
    // Choosing it continues the SAME demux attempt on that stream, at zero.
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil(
        [&] { return rehearsal.playing() && rehearsal.session()->snapshot().firstFrameSeen; },
        "observed playback of the chosen track");
    CHECK(rehearsal.producerOpens() == 1);
    REQUIRE(rehearsal.startRequests().size() == 1);
    CHECK(rehearsal.startRequests().front() == 0);
    REQUIRE(rehearsal.startAudioRequests().size() == 1);
    CHECK(rehearsal.startAudioRequests().front() == 2);
    CHECK(rehearsal.session()->snapshot().audioStream == 2);
}

TEST_CASE("end to end: a file with no routable audio is a named refusal") {
    const std::string uri = fixture("spike-long-aac.mkv");
    Rehearsal rehearsal({uri});
    rehearsal.io().inventory = flacOnlyInventory();
    rehearsal.key(ui::RemoteKey::Enter);
    rehearsal.runUntil(
        [&] {
            return rehearsal.app().sourceStatus().rfind("Cannot play", 0) == 0;
        },
        "the named refusal");
    CHECK(rehearsal.app().sourceStatus() ==
          "Cannot play: FLAC audio is not supported by this TV and no other track exists");
    CHECK_FALSE(rehearsal.app().snapshot().playerOwnsSurface);
    CHECK(rehearsal.startRequests().empty());
    CHECK(rehearsal.producerOpens() == 1);
}

#endif // SILO_HAVE_FFMPEG
