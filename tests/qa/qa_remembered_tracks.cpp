#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "media/player_session.hpp"
#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "player/media_io_worker.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
using namespace std::chrono;
using ui::RemoteKey;

// Use the actual selection results from the session, including its distinction
// between an admitted request and an applied track. Only the TV is scripted.
struct TrackMovie {
    const std::string uri = SILO_FIXTURE_DIR "/long-mixed.mkv";
    const std::string id = media::mediaIdentity(uri);
    const std::string source = media::sourceIdFor(uri);
    player::MediaIoWorker worker;
    testsupport::VirtualClock clock{duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count()};
    media::PlayerSession session{worker, std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{.inlineLoadCompleted = 1,
            .playingBeforePlayReturns = true, .framePerAcceptedVideo = true}),
        {.awaitStartDecision = true, .subtitleFontPath = SILO_FIXTURE_DIR "/DejaVuSans.ttf"}};
    media::LibraryStore saved;
    std::unique_ptr<platform::Application> app;
    ui::FrameTime now{};

    void frame() {
        now += 16ms;
        session.tick(clock.advance(16'000'000));
        app->step(now, {true, "qa-window"});
    }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
    template<class Predicate>
    void waitFor(Predicate ready) {
        const auto limit = steady_clock::now() + 4s;
        while (!ready() && steady_clock::now() < limit) {
            std::this_thread::sleep_for(2ms);
            frame();
            REQUIRE_MESSAGE(session.snapshot().phase != media::SessionPhase::Terminal,
                            session.snapshot().error);
        }
        REQUIRE_MESSAGE(ready(), session.snapshot().error);
    }
    void play() {
        using Open = platform::PlayerBinding::OpenState;
        platform::PlayerBinding binding;
        binding.open = [&](const auto& url, const auto& window, auto& error) {
            media::PlaybackRequest req;
            req.source.uri = url;
            req.windowId = window;
            REQUIRE(url == uri);
            REQUIRE_MESSAGE(session.open(req, error), error);
            return Open::Probing;
        };
        binding.poll = [&](auto&) {
            return session.snapshot().phase == media::SessionPhase::AwaitingStartDecision
                       ? Open::AwaitingStartDecision : Open::Probing;
        };
        binding.probe = [&] {
            platform::ProbeFacts probe;
            probe.resourceIdentity = id;
            probe.identityStrength = media::IdentityStrength::Verified;
            probe.streams = session.inventory()->streams;
            return probe;
        };
        binding.start = [&](int64_t start, int audio, auto&) {
            return session.continueOpen(start, audio);
        };
        binding.hudModel = [&] {
            ui::PlayerHudModel model;
            model.durationNs = session.snapshot().durationNs;
            if (session.snapshot().hasPosition) model.positionNs = session.snapshot().positionNs;
            return model;
        };
        binding.active = [&] { return session.snapshot().phase != media::SessionPhase::Terminal; };
        binding.playingObserved = [&] { return session.snapshot().playingObserved; };
        binding.audioSelection = [&] {
            auto result = session.audioSelection();
            if (result.activeIndex < 0) result.activeIndex = session.snapshot().audioStream;
            return result;
        };
        binding.selectAudio = [&](int index, auto&) { return session.selectAudio(index); };
        binding.subtitleSelection = [&] { return session.subtitleSelection(); };
        binding.selectSubtitle = [&](int index, auto&) { return session.selectSubtitle(index); };
        binding.disableSubtitles = [&](auto&) { return session.disableSubtitles(); };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        app->setLibrary(std::make_shared<media::LibraryStore>(saved));
        app->setPreferenceSink([&](const auto& preference) {
            REQUIRE(saved.recordPreference(preference));
        });
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
        frame();
        waitFor([&] { return session.snapshot().positionVerified; });
        REQUIRE(session.snapshot().playingObserved);
        REQUIRE(app->hud());
        REQUIRE(app->hud()->focusedId() == "player-hud-play");
    }
    void choose(RemoteKey direction, const char* row) {
        press(RemoteKey::Enter);
        REQUIRE(app->hud()->trackMenu());
        press(direction);
        REQUIRE(app->hud()->trackMenu()->focusedId() == row);
        press(RemoteKey::Enter);
        REQUIRE_FALSE(app->hud()->trackMenu());
    }
};
} // namespace

/// Reopen in remembered French, sample English, then switch back to French.
/// The next viewing should remember the last successfully applied language.
TEST_CASE("QA sampling English then returning to restored French saves French") {
    TrackMovie film;
    media::TrackPreference original;
    original.mediaId = film.id;
    original.sourceId = film.source;
    original.identityStrength = media::IdentityStrength::Verified;
    original.language = "fra";
    original.codec = "aac";
    REQUIRE(film.saved.recordPreference(original));
    film.play();
    REQUIRE(film.session.snapshot().audioStream == 2);
    film.press(RemoteKey::Right);
    film.press(RemoteKey::Right);
    REQUIRE(film.app->hud()->focusedId() == "player-hud-audio");
    const auto language = [&] {
        const auto* pref = film.saved.findPreference(film.id, film.source, media::TrackKind::Audio);
        REQUIRE(pref);
        return pref->language;
    };
    const auto switched = [&](int index) {
        const auto& audio = film.session.audioSelection();
        return audio.state == player::AudioSelectionState::Applied && audio.activeIndex == index;
    };
    film.choose(RemoteKey::Up, "track-row-0");
    film.waitFor([&] { return switched(1); });
    REQUIRE(language() == "eng");
    film.choose(RemoteKey::Down, "track-row-1");
    film.waitFor([&] { return switched(2); });
    film.frame();
    CAPTURE(film.session.audioSelection().revision);
    CAPTURE(film.session.snapshot().audioStream);
    CAPTURE(film.session.snapshot().playingObserved);
    CHECK(language() == "fra");
}

/// Enable the embedded subtitles, wait for the choice to be saved, then
/// select Off. On reopening, the old subtitle preference must stay off.
TEST_CASE("QA explicit subtitle Off replaces the saved embedded track") {
    TrackMovie film;
    film.play();
    for (int i = 0; i < 3; ++i) film.press(RemoteKey::Right);
    REQUIRE(film.app->hud()->focusedId() == "player-hud-subtitles");
    film.choose(RemoteKey::Down, "track-row-1");
    film.waitFor([&] { return film.session.subtitleSelection().appliedKnown; });
    const auto preference = [&] {
        return film.saved.findPreference(film.id, film.source, media::TrackKind::Subtitle);
    };
    REQUIRE(preference());
    REQUIRE_FALSE(preference()->explicitOff);
    REQUIRE(film.worker.subtitleState().streamIndex == 3);
    film.choose(RemoteKey::Up, "track-row-0");
    for (int i = 0; i < 20; ++i) film.frame();
    REQUIRE(film.worker.subtitleState().streamIndex == -1);
    REQUIRE(film.session.subtitleSelection().error.empty());
    REQUIRE(film.session.snapshot().playingObserved);
    REQUIRE(preference());
    CAPTURE(film.worker.subtitleState().streamIndex);
    CAPTURE(film.session.subtitleSelection().appliedKnown);
    CAPTURE(preference()->codec);
    CHECK(preference()->explicitOff);
}
