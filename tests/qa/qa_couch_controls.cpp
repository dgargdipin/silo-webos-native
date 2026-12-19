#include <doctest.h>

#include <chrono>
#include <linux/input.h>
#include <memory>
#include <string>
#include <utility>

#include "platform/application.hpp"
#include "platform/remote_input.hpp"

namespace {
using ui::RemoteKey;
using namespace std::chrono_literals;

struct MovieControls {
    ui::FrameTime now{};
    ui::PlayerHudModel model;
    int pauses = 0;
    int resumes = 0;
    int seeks = 0;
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
        const std::string uri = "https://cdn.test/movie.mkv?sig=QA_ONLY";
        model.durationNs = 600'000'000'000;
        model.positionNs = 75'000'000'000;
        platform::PlayerBinding binding;
        binding.open = [](const auto&, const auto&, auto&) {
            return platform::PlayerBinding::OpenState::AwaitingStartDecision;
        };
        binding.probe = [] {
            platform::ProbeFacts facts;
            player::StreamInfo video;
            video.kind = player::StreamKind::Video;
            video.index = 0;
            video.codecName = "h264";
            video.width = 1920;
            video.height = 1080;
            facts.streams.push_back(video);
            for (const char* language : {"eng", "fra", "spa"}) {
                player::StreamInfo track;
                track.kind = player::StreamKind::Audio;
                track.index = static_cast<int>(facts.streams.size());
                track.language = language;
                track.defaultTrack = track.index == 1;
                track.title = "Surround 5.1";
                track.codecName = "ac3";
                track.channels = 6;
                track.sampleRate = 48000;
                facts.streams.push_back(track);
            }
            return facts;
        };
        binding.start = [](int64_t, int, auto&) { return true; };
        binding.active = [] { return true; };
        binding.playingObserved = [] { return true; };
        binding.hudModel = [this] { return model; };
        binding.audioSelection = [] {
            player::AudioSelectionResult selection;
            selection.activeIndex = 1;
            return selection;
        };
        binding.pause = [this](auto&) {
            ++pauses;
            model.paused = true;
            return true;
        };
        binding.resume = [this](auto&) {
            ++resumes;
            model.paused = false;
            return true;
        };
        binding.seekTo = [this](int64_t, auto&) {
            ++seeks;
            return true;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->hud());
        REQUIRE(app->hud()->visible());
        REQUIRE(app->hud()->focusedId() == "player-hud-play");
    }
};
} // namespace

/// The UI stalls for a quarter second. The viewer taps OK again because
/// Pause still looks untouched. Both releases arrive before the next paint.
TEST_CASE("QA queued OK on Pause cannot immediately resume the movie") {
    MovieControls movie;
    movie.play();
    const auto* button = ui::findElement(movie.app->hud()->root(), "player-hud-play");
    REQUIRE(button);
    REQUIRE(button->text == "Pause");
    platform::RemoteInput remote;
    for (auto delay : {0ms, 160ms}) {
        REQUIRE_FALSE(remote.onKey(KEY_OK, true, movie.now + delay));
        const auto key = remote.onKey(KEY_OK, false, movie.now + delay + 70ms);
        REQUIRE(key == RemoteKey::Enter);
        REQUIRE(movie.app->enqueue(*key));
    }
    movie.now += 230ms;
    movie.frame();
    CAPTURE(movie.pauses);
    CAPTURE(movie.resumes);
    CAPTURE(movie.model.paused);
    CHECK(movie.pauses == 1);
    CHECK(movie.resumes == 0);
    CHECK(movie.model.paused);
}

/// While watching full screen, tap Right to bring back the controls. The
/// first direction should reveal them without skipping any dialogue.
TEST_CASE("QA Right reveals idle playback controls without seeking") {
    MovieControls movie;
    movie.play();
    movie.now += ui::PlayerHud::kAutoHideDelay;
    movie.frame();
    REQUIRE_FALSE(movie.app->hud()->visible());
    movie.press(RemoteKey::Right);
    CAPTURE(movie.seeks);
    CAPTURE(movie.app->hud()->visible());
    CHECK(movie.seeks == 0);
    CHECK(movie.app->hud()->visible());
    if (!movie.app->hud()->visible()) {
        movie.press(RemoteKey::Enter);
        CHECK(movie.app->hud()->visible());
    }
}

/// Open Audio to choose French on a multilingual remux. Both dubs have
/// identical muxer titles and channel counts but distinct language tags.
TEST_CASE("QA the Audio menu distinguishes French and Spanish Surround tracks") {
    MovieControls movie;
    movie.play();
    movie.press(RemoteKey::Right);
    movie.press(RemoteKey::Right);
    REQUIRE(movie.app->hud()->focusedId() == "player-hud-audio");
    movie.press(RemoteKey::Enter);
    const auto* menu = movie.app->hud()->trackMenu();
    REQUIRE(menu);
    REQUIRE(menu->model().rows.size() == 3);
    const auto* french = ui::findElement(menu->root(), "track-row-1");
    const auto* spanish = ui::findElement(menu->root(), "track-row-2");
    REQUIRE(french);
    REQUIRE(spanish);
    REQUIRE(french->focusable);
    REQUIRE(spanish->focusable);
    CAPTURE(menu->model().rows[1].streamIndex);
    CAPTURE(menu->model().rows[2].streamIndex);
    CHECK(french->text != spanish->text);
}
