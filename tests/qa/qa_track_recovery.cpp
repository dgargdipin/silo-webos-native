#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "media/player_session.hpp"
#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
using namespace std::chrono_literals;
using ui::RemoteKey;
using Open = platform::PlayerBinding::OpenState;
const std::string uri = "https://cdn.test/Episode.mkv?sig=QA_ONLY";

struct Episode {
    ui::FrameTime now{};
    platform::ProbeFacts probe;
    std::shared_ptr<media::LibraryStore> saved = std::make_shared<media::LibraryStore>();
    std::unique_ptr<platform::Application> app;

    Episode(const char* path, media::TrackKind kind, const std::string& language) {
        player::Demuxer movie;
        std::string error;
        REQUIRE_MESSAGE(movie.open(path, error), error);
        probe.streams = movie.streams();
        probe.resourceIdentity = "verified-episode";
        probe.identityStrength = media::IdentityStrength::Verified;
        media::TrackPreference choice;
        choice.mediaId = probe.resourceIdentity;
        choice.identityStrength = probe.identityStrength;
        choice.sourceId = media::sourceIdFor(uri);
        choice.kind = kind;
        choice.codec = kind == media::TrackKind::Audio ? "aac" : "subrip";
        choice.language = language;
        REQUIRE(saved->recordPreference(choice));
    }

    void frame() { app->step(now += 20ms, {true, "qa-window"}); }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
    void play(platform::PlayerBinding binding) {
        binding.probe = [&] { return probe; };
        binding.hudModel = [] {
            ui::PlayerHudModel model;
            model.durationNs = 60'000'000'000;
            return model;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        app->setLibrary(saved);
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
        frame();
        frame();
        REQUIRE(app->hud());
    }
};
} // namespace

/// Reopen an episode in saved French. The pipeline acknowledges PLAYING
/// during startup but the download stalls before the first sound packet.
/// A success notice for the dub needs evidence from the audio lane.
TEST_CASE("QA saved French is not announced before any audio reaches Feed") {
    Episode episode(SILO_FIXTURE_DIR "/dual-audio.mkv", media::TrackKind::Audio, "fra");
    testsupport::VirtualClock clock;
    testsupport::ScriptedMediaIo io;
    io.inventory = std::make_shared<player::OpenedMedia>();
    io.inventory->streams = episode.probe.streams;
    io.inventory->durationNs = 60'021'000'000;
    auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{.inlineLoadCompleted = 1,
            .playingBeforePlayReturns = true, .framePerAcceptedVideo = true});
    media::PlayerSession session(io, std::move(pipeline), {.awaitStartDecision = true});
    const auto tick = [&] { session.tick(clock.advance(20'000'000)); };
    platform::PlayerBinding binding;
    binding.open = [&](const auto& link, const auto& window, auto& error) {
        media::PlaybackRequest req;
        req.source.uri = link;
        req.windowId = window;
        REQUIRE_MESSAGE(session.open(req, error), error);
        return Open::Probing;
    };
    binding.poll = [&](auto&) {
        tick();
        REQUIRE(session.snapshot().phase == media::SessionPhase::AwaitingStartDecision);
        return Open::AwaitingStartDecision;
    };
    binding.start = [&](int64_t start, int index, auto&) {
        REQUIRE(index == 2);
        return session.continueOpen(start, index);
    };
    binding.active = [&] { return session.snapshot().phase != media::SessionPhase::Terminal; };
    binding.playingObserved = [&] { return session.snapshot().playingObserved; };
    binding.audioSelection = [&] {
        auto result = session.audioSelection();
        if (result.activeIndex < 0) result.activeIndex = session.snapshot().audioStream;
        return result;
    };
    episode.play(std::move(binding));
    REQUIRE(io.selection);
    REQUIRE(io.selection->audio == 2);
    for (int i = 0; i < 10; ++i) {
        tick();
        episode.frame();
    }
    const auto stalled = session.snapshot();
    REQUIRE(stalled.playingObserved);
    REQUIRE(stalled.fedAudio == 0);
    const auto* notice = episode.app->playbackNotice();
    const auto text = notice ? notice->text : std::string{};
    const bool announced = notice && notice->reasonCode ==
        platform::playbackNoticeReasonCode(platform::PlaybackNoticeReason::PreferenceRestored);
    // Confirm that the same attempt actually can accept French once supplied.
    io.pushVideo(io.selection->video, 0);
    io.pushAudio(2, 0);
    for (int i = 0; i < 5; ++i) tick();
    REQUIRE(session.snapshot().fedAudio > 0);
    CAPTURE(stalled.playingObserved);
    CAPTURE(stalled.fedAudio);
    CAPTURE(text);
    CHECK_FALSE(announced);
    std::string error;
    REQUIRE_MESSAGE(session.stop(error), error);
}

/// Turn saved captions Off, lose the preference write, then press Retry
/// after a refill timeout. Retry should keep Off on the same verified file.
TEST_CASE("QA Retry respects subtitle Off before its save reaches the library") {
    Episode episode(SILO_FIXTURE_DIR "/long-mixed.mkv", media::TrackKind::Subtitle, "");
    player::SelectionResult selection;
    bool timeout = false;
    bool attemptedOff = false;
    std::vector<int64_t> starts;
    int enables = 0;
    platform::PlayerBinding binding;
    binding.open = [&](const auto& link, const auto&, auto&) {
        REQUIRE(link == uri);
        timeout = false;
        selection = {};
        return Open::AwaitingStartDecision;
    };
    binding.start = [&](int64_t start, int, auto&) {
        starts.push_back(start);
        return true;
    };
    binding.active = [&] { return !timeout; };
    binding.playingObserved = [&] { return !timeout && !starts.empty(); };
    binding.verifiedPosition = [] { return 20'000'000'000LL; };
    binding.terminalReason = [&] {
        return timeout ? player::TerminalReason::RefillTimeout : player::TerminalReason::None;
    };
    binding.selectSubtitle = [&](int index, auto&) {
        ++enables;
        selection = {.requested = index, .applied = index, .revision = 1, .appliedKnown = true};
        return true;
    };
    binding.disableSubtitles = [&](auto&) {
        selection = {.requested = -1, .applied = -1, .revision = 2, .appliedKnown = true};
        return true;
    };
    binding.subtitleSelection = [&] { return selection; };
    episode.play(std::move(binding));
    REQUIRE(selection.applied == 3);
    episode.app->setPreferenceSink([&](const auto& p) { attemptedOff = p.explicitOff; });
    for (int i = 0; i < 3; ++i) episode.press(RemoteKey::Right);
    REQUIRE(episode.app->hud()->focusedId() == "player-hud-subtitles");
    episode.press(RemoteKey::Enter);
    episode.press(RemoteKey::Up);
    REQUIRE(episode.app->hud()->trackMenu());
    REQUIRE(episode.app->hud()->trackMenu()->focusedRow() == 0);
    episode.press(RemoteKey::Enter);
    episode.frame();
    REQUIRE(selection.applied == -1);
    REQUIRE(attemptedOff);
    timeout = true;
    episode.frame();
    REQUIRE(episode.app->snapshot().state.focusedElement == "recovery-retry");
    episode.press(RemoteKey::Enter);
    episode.frame();
    REQUIRE(starts.size() == 2);
    REQUIRE(starts.back() == 20'000'000'000);
    CAPTURE(attemptedOff);
    CAPTURE(starts.back());
    CAPTURE(enables);
    CHECK(selection.applied == -1);
}
