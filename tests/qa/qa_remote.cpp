#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "platform/application.hpp"

// qa_tests omits the application and overlay sources. Keep the menu and
// prompt implementations separate because each defines its own label().
#include "platform/application.cpp"
#include "ui/player_hud.cpp"

namespace {
using ui::RemoteKey;
constexpr int64_t second = 1'000'000'000;

struct RemoteMovie {
    ui::FrameTime now{};
    ui::PlayerHudModel model;
    std::vector<int64_t> seeks;
    std::vector<int> jumps;
    std::unique_ptr<platform::Application> app;

    void open(bool withChapters) {
        model.durationNs = 180 * second;
        model.positionNs = 75 * second;
        platform::PlayerBinding binding;
        binding.open = [](const auto&, const auto&, auto&) {
            return platform::PlayerBinding::OpenState::AwaitingStartDecision;
        };
        binding.probe = [withChapters] {
            platform::ProbeFacts facts;
            if (withChapters) {
                std::vector<player::Chapter> chapters = {
                    {0, 60 * second, "Intro"}, {60 * second, 120 * second, "Act One"},
                    {120 * second, 180 * second, "Act Two"}};
                facts.chapters = std::make_shared<player::ChapterNavigation>(chapters, 180 * second);
            }
            return facts;
        };
        binding.start = [](int64_t, int, std::string&) { return true; };
        binding.active = [] { return true; };
        binding.playingObserved = [] { return true; };
        binding.hudModel = [this] { return model; };
        // Next can disappear while the position is unknown. A second OK
        // may now reach the transport button instead of another chapter.
        binding.pause = [this](auto&) {
            model.paused = true;
            return true;
        };
        binding.resume = [this](auto&) {
            model.paused = false;
            return true;
        };
        // As in main.cpp, the HUD gets no position while landing is pending.
        binding.seekTo = [this](int64_t target, auto&) {
            seeks.push_back(target);
            model.positionNs.reset();
            return true;
        };
        binding.seekChapter = [this](int index, auto&) {
            jumps.push_back(index);
            model.positionNs.reset();
            return true;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now, "", true), std::move(binding));
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter,
                             "https://example.test/movie.mkv"}).accepted);
        frame();
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter,
                             "https://example.test/movie.mkv"}).accepted);
        frame();
        REQUIRE(app->hud());
        REQUIRE(app->hud()->focusedId() == "player-hud-play");
    }

    void frame() {
        now += std::chrono::milliseconds(20);
        app->step(now, {true, "qa-window"});
    }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
};
} // namespace

/// Commit a ten-second preview, wait for the landing, then preview and
/// commit another ten seconds without moving focus.
TEST_CASE("QA Right still seeks after the previous timeline jump lands") {
    RemoteMovie movie;
    movie.open(false);
    movie.press(RemoteKey::Up);
    movie.press(RemoteKey::Up);
    REQUIRE(movie.app->hud()->focusedId() == "player-hud-track");
    movie.press(RemoteKey::Right);
    REQUIRE(movie.seeks.empty());
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.seeks.size() == 1);
    REQUIRE(movie.seeks.back() == 85 * second);
    movie.model.positionNs = 85 * second;
    movie.frame();
    const auto focusAfterLanding = movie.app->hud()->focusedId();
    CAPTURE(focusAfterLanding);
    movie.press(RemoteKey::Right);
    movie.press(RemoteKey::Enter);
    CAPTURE(movie.seeks.size());
    CHECK(movie.seeks.size() == 2);
    CHECK(movie.seeks.back() == 95 * second);
}

/// Double-tap Next in Act One before Act Two has appeared. An unknown
/// position during the jump must never send the viewer back to Act One.
TEST_CASE("QA a second Next during a chapter seek cannot rewind the movie") {
    RemoteMovie movie;
    movie.open(true);
    for (int step = 0; step < 3; ++step) movie.press(RemoteKey::Right);
    REQUIRE(movie.app->hud()->focusedId() == "player-hud-chapter-next");
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.jumps.size() == 1);
    REQUIRE(movie.jumps.front() == 2);
    REQUIRE_FALSE(movie.model.positionNs.has_value());
    CAPTURE(movie.app->hud()->focusedId());
    movie.press(RemoteKey::Enter);
    CAPTURE(movie.model.paused);
    CAPTURE(movie.jumps.size());
    CAPTURE(movie.jumps.front());
    CHECK(movie.jumps.back() == 2);
}
