#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "platform/application.hpp"

namespace {
using ui::RemoteKey;
using namespace std::chrono_literals;
constexpr int64_t second = 1'000'000'000;

struct RemotePlayback {
    ui::FrameTime now{};
    ui::PlayerHudModel model;
    platform::ProbeFacts probe;
    bool timedOut = false;
    player::AudioSelectionResult audio;
    std::string attemptedSave;
    std::vector<int> jumps;
    std::vector<int64_t> starts;
    std::unique_ptr<platform::Application> app;

    void frame() {
        now += 20ms;
        app->step(now, {true, "qa-window"});
    }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
    void play() {
        const std::string uri = "https://cdn.test/film.mkv?sig=QA_ONLY";
        probe.resourceIdentity = "verified-film";
        probe.identityStrength = media::IdentityStrength::Verified;
        platform::PlayerBinding binding;
        binding.open = [this, uri](const auto& link, const auto&, auto&) {
            REQUIRE(link == uri);
            timedOut = false;
            audio = {};
            return platform::PlayerBinding::OpenState::AwaitingStartDecision;
        };
        binding.probe = [this] { return probe; };
        binding.start = [this](int64_t start, int index, auto&) {
            const auto plan = player::planPlaybackRoute(probe.streams, *model.durationNs, index);
            REQUIRE_MESSAGE(plan.playable(), plan.error);
            starts.push_back(start);
            audio.activeIndex = plan.audio.streamIndex;
            return true;
        };
        binding.audioSelection = [this] { return audio; };
        binding.selectAudio = [this](int index, auto&) {
            const auto plan = player::planPlaybackRoute(probe.streams, *model.durationNs, index);
            REQUIRE_MESSAGE(plan.playable(), plan.error);
            audio.activeIndex = plan.audio.streamIndex;
            audio.requestedIndex = index;
            audio.state = player::AudioSelectionState::Applied;
            ++audio.revision;
            return true;
        };
        binding.seekChapter = [this](int index, auto&) {
            jumps.push_back(index);
            return true;
        };
        binding.active = [this] { return !timedOut; };
        binding.playingObserved = [this] { return !timedOut && !starts.empty(); };
        binding.verifiedPosition = [this] { return model.positionNs; };
        binding.hudModel = [this] { return model; };
        binding.terminalReason = [this] {
            return timedOut ? player::TerminalReason::RefillTimeout : player::TerminalReason::None;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        app->setLibrary(std::make_shared<media::LibraryStore>());
        // Simulate an unwritable preferences sidecar. The committed snapshot
        // stays empty even though this attempt successfully switched tracks.
        app->setPreferenceSink([this](const auto& choice) { attemptedSave = choice.language; });
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(starts == std::vector<int64_t>{0});
        REQUIRE(app->hud());
        REQUIRE(app->hud()->focusedId() == "player-hud-play");
    }
};
} // namespace

/// Switch to French while preference storage is unavailable. After a network
/// stall, Retry on the same verified file must preserve French or ask again.
TEST_CASE("QA Retry keeps the applied dub when saving preferences failed") {
    player::Demuxer fixture;
    std::string error;
    REQUIRE_MESSAGE(fixture.open(SILO_FIXTURE_DIR "/dual-audio.mkv", error), error);
    RemotePlayback movie;
    movie.probe.streams = fixture.streams();
    movie.model.durationNs = fixture.durationNs();
    movie.model.positionNs = 20 * second;
    movie.play();
    REQUIRE(movie.audio.activeIndex == 1);
    movie.press(RemoteKey::Right);
    movie.press(RemoteKey::Right);
    REQUIRE(movie.app->hud()->focusedId() == "player-hud-audio");
    movie.press(RemoteKey::Enter);
    movie.press(RemoteKey::Down);
    REQUIRE(movie.app->hud()->trackMenu());
    REQUIRE(movie.app->hud()->trackMenu()->focusedRow() == 1);
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.audio.activeIndex == 2);
    REQUIRE(movie.attemptedSave == "fra");

    movie.timedOut = true;
    movie.frame();
    REQUIRE(movie.app->snapshot().state.focusedElement == "recovery-retry");
    movie.press(RemoteKey::Enter);
    movie.frame();
    CAPTURE(movie.attemptedSave);
    CAPTURE(movie.starts.size());
    CAPTURE(movie.starts.back());
    if (movie.starts.size() == 1) {
        REQUIRE(movie.app->hud());
        REQUIRE(movie.app->hud()->trackMenu());
        CHECK(movie.app->hud()->trackMenu()->model().kind == ui::TrackMenuModel::Kind::Audio);
    } else {
        REQUIRE(movie.starts.size() == 2);
        CHECK(movie.starts.back() == 20 * second);
        CHECK(movie.audio.activeIndex == 2);
    }
}

/// Press Next while the HUD names Act One. The application misses a frame
/// and processes OK just after the movie crosses into that chapter.
TEST_CASE("QA Next at the chapter boundary cannot skip the displayed act") {
    RemotePlayback movie;
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    movie.probe.streams = {video};
    movie.model.durationNs = 180 * second;
    movie.model.positionNs = 59 * second;
    movie.probe.chapters = std::make_shared<player::ChapterNavigation>(
        std::vector<player::Chapter>{{0, 60 * second, "Intro"}, {60 * second, 120 * second, "Act One"},
                                     {120 * second, 180 * second, "Act Two"}}, *movie.model.durationNs);
    movie.play();
    for (int i = 0; i < 3; ++i) movie.press(RemoteKey::Right);
    REQUIRE(movie.app->hud()->focusedId() == "player-hud-chapter-next");
    const auto* label = ui::findElement(movie.app->hud()->root(), "player-hud-next-chapter");
    REQUIRE(label);
    REQUIRE(label->visible);
    const auto shown = label->text;
    REQUIRE(shown.find("Act One") != std::string::npos);
    REQUIRE(movie.app->enqueue(RemoteKey::Enter));
    movie.now += 1s;
    movie.model.positionNs = 60 * second + 20'000'000;
    movie.frame();
    CAPTURE(shown);
    CAPTURE(*movie.model.positionNs);
    REQUIRE(movie.jumps.size() <= 1);
    if (!movie.jumps.empty()) CHECK(movie.jumps.front() == 1);
}
