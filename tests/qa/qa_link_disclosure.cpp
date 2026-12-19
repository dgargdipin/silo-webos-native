#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "media/sources_model.hpp"
#include "platform/application.hpp"

/// Reopen a validator-free download through Continue Watching. The Detail
/// shortcut must disclose the weak match before committing a 15-minute jump,
/// just as the ordinary resume prompt does when opening the saved link.
TEST_CASE("QA Continue Watching discloses an unverified link before resuming") {
    using ui::RemoteKey;
    constexpr int64_t second = 1'000'000'000;
    const std::string uri = "https://cdn.test/download/movie.mkv?sig=QA_DOWNLOAD";
    const std::string id = "uncertain-movie-by-length";
    constexpr auto strength = media::IdentityStrength::Uncertain;
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress(id, "Film", media::redactUri(uri), strength, 900 * second,
                            7200 * second, 1000, media::sourceIdFor(uri));
    std::vector<int64_t> starts;
    platform::PlayerBinding binding;
    binding.open = [&](const auto& url, const auto&, auto&) {
        REQUIRE(url == uri);
        return platform::PlayerBinding::OpenState::AwaitingStartDecision;
    };
    binding.probe = [&] {
        platform::ProbeFacts probe;
        probe.resourceIdentity = id;
        probe.identityStrength = strength;
        return probe;
    };
    binding.resumeFacts = [&](const auto&) {
        const auto* entry = library->find(id);
        REQUIRE(entry);
        return platform::ResumeFacts{id, entry->identityStrength, entry->watched, entry->positionNs};
    };
    binding.start = [&](int64_t start, int, auto&) {
        starts.push_back(start);
        return true;
    };
    binding.active = [] { return true; };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    ui::FrameTime now{};
    platform::Application app(std::make_unique<platform::ShellRuntime>(now), std::move(binding));
    const auto frame = [&] {
        now += std::chrono::milliseconds(20);
        app.step(now, {true, "qa-window"});
    };
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
    frame();
    app.setLibrary(library);
    REQUIRE(app.snapshot().state.focusedElement == "home-cw-0");
    REQUIRE(app.enqueue(RemoteKey::Enter));
    frame();
    REQUIRE(app.snapshot().state.focusedElement == "detail-play");
    std::string button, caption;
    bool warned = false;
    for (const auto& element : app.snapshot().state.elements) {
        if (!element.visible) continue;
        if (element.id == "detail-play") button = element.text;
        if (element.id == "detail-resume") caption = element.text;
        if (element.text.find("could not be verified") != std::string::npos ||
            element.text.find("unverified") != std::string::npos) warned = true;
    }
    REQUIRE(button.starts_with("Resume"));
    REQUIRE(app.enqueue(RemoteKey::Enter));
    frame();
    frame();
    CAPTURE(button);
    CAPTURE(caption);
    CAPTURE(app.snapshot().state.resume.identityStrength);
    CAPTURE(warned);
    const auto startNs = starts.empty() ? -1 : starts.front();
    CAPTURE(startNs);
    CHECK(warned);
    REQUIRE(starts.empty());
    REQUIRE(app.resumePrompt());
    CHECK(app.resumePrompt()->focusedId() == ui::ResumePrompt::kResumeId);
    bool confirmedWarning = false;
    for (const auto& element : app.snapshot().state.elements)
        if (element.visible && element.id == ui::ResumePrompt::kResumeId &&
            element.text.find("could not be verified") != std::string::npos)
            confirmedWarning = true;
    CHECK(confirmedWarning);
    REQUIRE(app.enqueue(RemoteKey::Enter));
    frame();
    REQUIRE(starts == std::vector<int64_t>{900 * second});
}

/// A media proxy wraps a signed origin URL in its file parameter. Keep
/// the full URL for playback without exposing the inner token on Home.
TEST_CASE("QA Home keeps the signature inside a proxy file URL private") {
    const std::string uri = "https://proxy.test/play?file=https%3A%2F%2Fcdn.test%2F"
                            "Film.mkv%3Fsig%3DQA_INNER_SECRET&sig=QA_OUTER_SECRET";
    ui::FrameTime now{};
    auto shell = std::make_unique<platform::ShellRuntime>(now);
    auto* sources = shell.get();
    platform::Application app(std::move(shell), {});
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, ui::RemoteKey::Enter, uri}).accepted);
    app.step(now + std::chrono::milliseconds(16), {});
    REQUIRE(app.snapshot().state.route == "home");
    REQUIRE(sources->openSavedSource(uri));
    const auto pending = sources->takePendingOpen();
    REQUIRE(pending);
    REQUIRE(pending->uri == uri);
    const auto label = media::displayTitle(uri);
    CAPTURE(label);
    std::string exposedBy;
    for (const auto& element : app.snapshot().state.elements) {
        if (!element.visible) continue;
        if (element.text.find("QA_INNER_SECRET") != std::string::npos ||
            element.text.find("QA_OUTER_SECRET") != std::string::npos) {
            exposedBy = element.id;
            break;
        }
    }
    CAPTURE(exposedBy);
    CHECK(exposedBy.empty());
}
