#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "media/sources_model.hpp"
#include "platform/application.hpp"

namespace {
using ui::RemoteKey;
constexpr int64_t second = 1'000'000'000;

struct LinkPlayer {
    const std::string uri = "https://cdn.test/current.mkv";
    ui::FrameTime now{};
    platform::ProbeFacts probe;
    std::shared_ptr<media::LibraryStore> library = std::make_shared<media::LibraryStore>();
    ui::PlayerHudModel model;
    bool timedOut = false;
    int opens = 0;
    std::vector<int64_t> starts;
    std::vector<int64_t> seeks;
    std::unique_ptr<platform::Application> app;

    LinkPlayer() {
        model.durationNs = 600 * second;
        model.positionNs = 75 * second;
        platform::PlayerBinding binding;
        binding.open = [this](const auto& url, const auto&, auto&) {
            REQUIRE(url == uri);
            ++opens;
            timedOut = false;
            return platform::PlayerBinding::OpenState::Probing;
        };
        binding.poll = [](auto&) { return platform::PlayerBinding::OpenState::AwaitingStartDecision; };
        binding.probe = [this] { return probe; };
        binding.resumeFacts = [this](const auto&) {
            platform::ResumeFacts facts;
            facts.identity = probe.resourceIdentity;
            if (const auto* entry = library->find(facts.identity)) {
                facts.identityStrength = entry->identityStrength;
                facts.watched = entry->watched;
                facts.positionNs = entry->positionNs;
            }
            return facts;
        };
        binding.stop = [](const auto&, auto&) { return true; };
        binding.start = [this](int64_t start, int, auto&) {
            starts.push_back(start);
            return true;
        };
        binding.hudModel = [this] { return model; };
        binding.seekTo = [this](int64_t target, auto&) {
            seeks.push_back(target);
            return true;
        };
        binding.active = [this] { return !timedOut; };
        binding.playingObserved = [this] { return !starts.empty() && !timedOut; };
        binding.verifiedPosition = [this] { return model.positionNs; };
        binding.terminalReason = [this] {
            return timedOut ? player::TerminalReason::RefillTimeout : player::TerminalReason::None;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
    }

    void frame() {
        now += std::chrono::milliseconds(20);
        app->step(now, {true, "qa-window"});
    }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
    void play() {
        REQUIRE(app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
        frame();
        frame();
        REQUIRE(starts == std::vector<int64_t>{0});
        REQUIRE(app->hud());
    }
};
} // namespace

/// Choose Resume for last night's movie in Continue Watching. The same saved
/// URL now serves a different verified film with no checkpoint of its own.
TEST_CASE("QA Resume on a replaced link cannot start the replacement at zero") {
    LinkPlayer movie;
    movie.library->recordProgress("verified-A", "Last night's movie", movie.uri,
                                  media::IdentityStrength::Verified, 75 * second, 600 * second,
                                  1000, media::sourceIdFor(movie.uri));
    movie.probe.resourceIdentity = "verified-B";
    movie.probe.identityStrength = media::IdentityStrength::Verified;
    movie.app->setLibrary(movie.library);
    REQUIRE(movie.app->snapshot().state.focusedElement == "home-cw-0");
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.app->snapshot().state.focusedElement == "detail-play");
    std::string button;
    for (const auto& element : movie.app->snapshot().state.elements)
        if (element.id == "detail-play") button = element.text;
    REQUIRE(button.starts_with("Resume"));
    movie.press(RemoteKey::Enter);
    movie.frame();
    REQUIRE(movie.opens == 1);
    CAPTURE(button);
    CAPTURE(movie.probe.resourceIdentity);
    CAPTURE(movie.app->snapshot().state.resume.identityKnown);
    const int64_t startNs = movie.starts.empty() ? -1 : movie.starts.front();
    CAPTURE(startNs);
    CHECK(movie.starts.empty());
}

/// A pasted link stalls at 1:15. Both probes know only the same locator and
/// length. Retry must not treat that weak match as proof of the same cut.
TEST_CASE("QA Retry cannot auto-start on a length-only match") {
    LinkPlayer movie;
    movie.probe.resourceIdentity = "uncertain-current-5242880";
    movie.probe.identityStrength = media::IdentityStrength::Uncertain;
    movie.play();
    movie.timedOut = true;
    movie.frame();
    REQUIRE(movie.app->snapshot().state.focusedElement == "recovery-retry");
    movie.press(RemoteKey::Enter);
    movie.frame();
    CAPTURE(movie.opens);
    CAPTURE(std::string(media::identityStrengthName(movie.probe.identityStrength)));
    CAPTURE(movie.starts.back());
    CHECK(movie.starts.size() == 1);
}

/// At 1:15 preview 1:25. A final Right repeat and OK arrive before the next
/// paint. OK can commit the visible time or be ignored, never skip to 1:35.
TEST_CASE("QA a queued Right repeat cannot commit an unseen scrub time") {
    LinkPlayer movie;
    movie.play();
    movie.press(RemoteKey::Up);
    movie.press(RemoteKey::Up);
    REQUIRE(movie.app->hud()->focusedId() == "player-hud-track");
    movie.press(RemoteKey::Right);
    const auto shown = movie.app->hud()->scrubPreviewNs();
    REQUIRE(shown == 85 * second);
    const auto* preview = ui::findElement(movie.app->hud()->root(), ui::PlayerHud::kScrubPreviewId);
    REQUIRE(preview);
    REQUIRE(preview->visible);
    const auto label = preview->text;
    REQUIRE(label == "Preview 0:01:25");
    REQUIRE(movie.seeks.empty());
    REQUIRE(movie.app->enqueue(RemoteKey::Right));
    REQUIRE(movie.app->enqueue(RemoteKey::Enter));
    movie.frame();
    CAPTURE(label);
    CAPTURE(*shown);
    CAPTURE(movie.seeks.size());
    REQUIRE(movie.seeks.size() <= 1);
    if (!movie.seeks.empty()) CHECK(movie.seeks.front() == *shown);
}
