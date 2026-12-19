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

struct Remote {
    ui::FrameTime now{};
    platform::Application app;

    explicit Remote(platform::PlayerBinding binding = {})
        : app(std::make_unique<platform::ShellRuntime>(now), std::move(binding)) {}

    void frame() { app.step(now += 20ms, {true, "qa-window"}); }
    void add(const std::string& uri) {
        REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
    }
    void press(RemoteKey key) {
        REQUIRE(app.enqueue(key));
        frame();
    }
    std::string focusedLabel() const {
        const auto& state = app.snapshot().state;
        for (const auto& element : state.elements)
            if (element.id == state.focusedElement && element.visible) return element.text;
        return {};
    }
};
} // namespace

/// Reach the last chapter of an untrimmed movie. The remote must not
/// land on an enabled Next ch button when no later chapter exists.
TEST_CASE("QA Next is disabled during the final chapter") {
    constexpr int64_t second = 1'000'000'000;
    ui::PlayerHudModel model;
    model.durationNs = 120 * second;
    model.chapters = player::ChapterNavigation(
        {{0, 60 * second, "Feature"}, {60 * second, 120 * second, "Credits"}},
        *model.durationNs);
    const auto offersNext = [&](int64_t position) {
        model.positionNs = position;
        ui::PlayerHud hud(model, {});
        for (int i = 0; i < 3; ++i) hud.handleKey(RemoteKey::Right, {});
        const auto* next = ui::findElement(hud.root(), "player-hud-chapter-next");
        return next && next->visible && next->enabled && next->focusable &&
               hud.focusedId() == next->id;
    };
    REQUIRE(offersNext(30 * second));
    REQUIRE(model.chapters->nextIndex(90 * second) == -1);
    CHECK_FALSE(offersNext(90 * second));
}

/// Focus episode two in Sources. A trailing Down repeat and OK arrive
/// together before the next paint. Never start the unseen third episode.
TEST_CASE("QA Sources cannot play an unseen episode on a queued Down and OK") {
    std::vector<std::string> opens;
    platform::PlayerBinding binding;
    binding.open = [&](const auto& uri, const auto&, auto&) {
        opens.push_back(uri);
        return platform::PlayerBinding::OpenState::Probing;
    };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    Remote remote(std::move(binding));
    const std::string first = "https://cdn.test/E01.mkv";
    const std::string second = "https://cdn.test/E02.mkv";
    const std::string third = "https://cdn.test/E03.mkv";
    for (const auto& uri : {first, second, third}) remote.add(uri);
    remote.press(RemoteKey::Up);
    remote.press(RemoteKey::Right);
    REQUIRE(remote.app.snapshot().state.focusedElement == "topbar-sources");
    remote.press(RemoteKey::Enter);
    remote.press(RemoteKey::Down);
    REQUIRE(remote.app.snapshot().state.route == "sources");
    if (remote.focusedLabel() == third) remote.press(RemoteKey::Up);
    if (remote.focusedLabel() == first) remote.press(RemoteKey::Down);
    const auto shown = remote.focusedLabel();
    REQUIRE(shown == second);
    REQUIRE(opens.empty());
    REQUIRE(remote.app.enqueue(RemoteKey::Down));
    REQUIRE(remote.app.enqueue(RemoteKey::Enter));
    remote.frame();
    CAPTURE(shown);
    REQUIRE(opens.size() <= 1);
    if (!opens.empty()) CHECK(opens.front() == second);
}

/// Play a single pasted Profile 7 remux. After refusing its enhancement
/// layer, Versions must not send the viewer back to the same rejected file.
TEST_CASE("QA a lone Dolby Vision link offers no dead end Versions action") {
    const std::string uri = "https://cdn.test/Film.DV.mkv";
    int starts = 0, stops = 0;
    platform::PlayerBinding binding;
    binding.open = [&](const auto& link, const auto&, auto&) {
        REQUIRE(link == uri);
        return platform::PlayerBinding::OpenState::AwaitingStartDecision;
    };
    binding.probe = [] {
        platform::ProbeFacts probe;
        player::StreamInfo video;
        video.kind = player::StreamKind::Video;
        video.index = 0;
        video.codecName = "hevc";
        video.width = 3840;
        video.height = 2160;
        video.hasDovi = true;
        video.dovi = {7, 6, true, true, true, 6};
        probe.streams.push_back(video);
        return probe;
    };
    binding.start = [&](int64_t, int, auto&) { ++starts; return true; };
    binding.active = [&] { return stops == 0; };
    binding.stop = [&](const auto&, auto&) { ++stops; return true; };
    Remote remote(std::move(binding));
    remote.add(uri);
    remote.press(RemoteKey::Enter);
    REQUIRE(remote.app.snapshot().state.route == "detail");
    remote.press(RemoteKey::Enter);
    REQUIRE(starts == 0);
    REQUIRE(stops == 1);
    REQUIRE(remote.app.recoverySheet());
    const auto action = remote.focusedLabel();
    if (action == "Versions") {
        remote.press(RemoteKey::Enter);
        REQUIRE(remote.app.snapshot().state.route == "detail");
        const auto row = remote.focusedLabel();
        CAPTURE(action);
        CAPTURE(row);
        CHECK(row.find(uri) == std::string::npos);
    } else {
        CHECK(action == "Back");
    }
}
