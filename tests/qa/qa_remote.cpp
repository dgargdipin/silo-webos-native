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
        press(RemoteKey::Enter);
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

/// Skip ten seconds on the timeline, wait for the landing, then press Right
/// again without moving focus. The second press should skip another ten seconds.
TEST_CASE("QA Right still seeks after the previous timeline jump lands") {
    RemoteMovie movie;
    movie.open(false);
    movie.press(RemoteKey::Up);
    movie.press(RemoteKey::Right);
    REQUIRE(movie.seeks.size() == 1);
    REQUIRE(movie.seeks.back() == 85 * second);
    movie.model.positionNs = 85 * second;
    movie.frame();
    const auto focusAfterLanding = movie.app->hud()->focusedId();
    CAPTURE(focusAfterLanding);
    movie.press(RemoteKey::Right);
    CAPTURE(movie.seeks.size());
    CHECK(movie.seeks.back() == 95 * second);
}

/// Double-tap Next in Act One before Act Two has appeared. An unknown
/// position during the jump must never send the viewer back to Act One.
TEST_CASE("QA a second Next during a chapter seek cannot rewind the movie") {
    RemoteMovie movie;
    movie.open(true);
    movie.press(RemoteKey::Right);
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.jumps.size() == 1);
    REQUIRE(movie.jumps.front() == 2);
    REQUIRE_FALSE(movie.model.positionNs.has_value());
    movie.press(RemoteKey::Enter);
    CAPTURE(movie.jumps.size());
    CAPTURE(movie.jumps.front());
    CHECK(movie.jumps.back() == 2);
}
