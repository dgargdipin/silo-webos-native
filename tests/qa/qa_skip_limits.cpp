#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "platform/application.hpp"

namespace {
using namespace std::chrono_literals;
using ui::RemoteKey;
constexpr int64_t second = 1'000'000'000;

struct SkipMovie {
    ui::FrameTime now{};
    ui::PlayerHudModel model;
    std::vector<int64_t> jumps;
    int stops = 0;
    std::unique_ptr<platform::Application> app;

    void frame() {
        now += 20ms;
        app->step(now, {true, "qa-window"});
    }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
    void focusSkip(int64_t position) {
        const std::string uri = "https://cdn.test/film.mkv";
        model.durationNs = 600 * second;
        model.positionNs = position;
        platform::PlayerBinding binding;
        binding.open = [](const auto&, const auto&, auto&) {
            return platform::PlayerBinding::OpenState::AwaitingStartDecision;
        };
        binding.probe = [] { return platform::ProbeFacts{}; };
        binding.start = [](int64_t, int, auto&) { return true; };
        binding.active = [this] { return stops == 0; };
        binding.playingObserved = [] { return true; };
        binding.hudModel = [this] { return model; };
        binding.holdReason = [this] {
            return model.buffering ? player::HoldReason::Seeking : player::HoldReason::None;
        };
        binding.seekTo = [this](int64_t target, auto&) {
            jumps.push_back(target);
            model.positionNs.reset();
            model.buffering = true;
            return true;
        };
        binding.stop = [this](const auto&, auto&) {
            ++stops;
            return true;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
        frame();
        REQUIRE(app->hud());
        press(RemoteKey::Right);
        REQUIRE(app->hud()->focusedId() == "player-hud-skip-forward");
    }
};
} // namespace

/// Press +10s with five seconds of credits left. The picture advances
/// another quarter second before the app processes OK on the next frame.
TEST_CASE("QA a late OK on plus ten cannot seek beyond the movie duration") {
    SkipMovie movie;
    movie.focusSkip(595 * second);
    REQUIRE(movie.app->enqueue(RemoteKey::Enter));
    movie.now += 230ms;
    movie.model.positionNs = 595 * second + 250'000'000;
    movie.frame();
    CAPTURE(*movie.model.durationNs);
    REQUIRE(movie.jumps.size() <= 1);
    if (!movie.jumps.empty()) CHECK(movie.jumps.front() <= *movie.model.durationNs);
}

/// A skip on a slow download takes six seconds to land. Keep the controls
/// available while waiting so one Back dismisses them without ending playback.
TEST_CASE("QA Back during a slow skip does not leave the movie") {
    SkipMovie movie;
    movie.focusSkip(75 * second);
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.jumps == std::vector<int64_t>{85 * second});
    REQUIRE(movie.app->hud()->visible());
    for (int i = 0; i < 300; ++i) movie.frame();
    REQUIRE(movie.model.buffering);
    REQUIRE_FALSE(movie.model.positionNs);
    REQUIRE(movie.app->hud());
    const bool visible = movie.app->hud()->visible();
    CAPTURE(visible);
    movie.press(RemoteKey::Back);
    CAPTURE(movie.app->snapshot().state.route);
    CHECK(visible);
    CHECK(movie.stops == 0);
}
