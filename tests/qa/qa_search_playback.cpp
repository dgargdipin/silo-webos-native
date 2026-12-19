#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "ether/session.hpp"
#include "platform/application.hpp"

/// Open a saved signed link from Search after its authorization lapses.
/// When the probe fails, explain the failure on the screen the viewer sees.
TEST_CASE("QA Search shows the refusal when a signed result returns HTTP 403") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    using Open = platform::PlayerBinding::OpenState;
    const std::string uri = "https://cdn.test/Concert.mkv?sig=QA_EXPIRED";
    ui::FrameTime now{};
    auto shell = std::make_unique<platform::ShellRuntime>(now);
    auto* browser = shell.get();
    int probes = 0;
    platform::PlayerBinding binding;
    binding.open = [&](const auto& link, const auto&, auto&) {
        REQUIRE(link == uri);
        ++probes;
        return Open::Probing;
    };
    binding.poll = [](std::string& error) {
        error = "media open failed: avformat_open_input failed (range-avio): HTTP 403";
        return Open::Failed;
    };
    binding.hudModel = [] { return ui::PlayerHudModel{}; };
    platform::Application app(std::move(shell), std::move(binding));
    const auto frame = [&] { app.step(now += 20ms, {true, "qa-window"}); };
    const auto press = [&](RemoteKey key) {
        REQUIRE(app.enqueue(key));
        frame();
    };
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
    frame();
    REQUIRE(browser->openSearch());
    std::string error;
    REQUIRE_MESSAGE(browser->commitSearchText("Concert", error), error);
    frame();
    for (int i = 0; i < 4; ++i) press(RemoteKey::Down);
    for (int i = 0; i < 3; ++i) press(RemoteKey::Right);
    REQUIRE(browser->focusedId() == "search-results");
    press(RemoteKey::Enter);
    REQUIRE(browser->focusedId().starts_with("search-result-"));
    press(RemoteKey::Enter);
    REQUIRE(probes == 1);
    REQUIRE(app.snapshot().playerOwnsSurface);
    frame();
    REQUIRE_FALSE(app.snapshot().playerOwnsSurface);
    const auto& state = app.snapshot().state;
    std::string status;
    bool explained = false;
    for (const auto& element : state.elements) {
        if (!element.visible) continue;
        if (element.id == "search-status") status = element.text;
        if (element.text.find("403") != std::string::npos ||
            element.text.find("Cannot play") != std::string::npos ||
            element.text.find("expired") != std::string::npos)
            explained = true;
    }
    CAPTURE(state.route);
    CAPTURE(state.focusedElement);
    CAPTURE(browser->sourceStatus());
    CAPTURE(status);
    CHECK(explained);
}

/// On a shared TV switch Ether profiles, then search for a title the
/// previous viewer finished. Their watched history belongs to that profile.
TEST_CASE("QA Search keeps completed Ether movies inside their viewing profile") {
    platform::ShellRuntime shell({});
    const auto switchTo = [&](const std::string& profile) {
        ether::EtherSettings settings;
        settings.baseUrl = "https://ether.test";
        settings.serverId = "server";
        settings.accountId = "family";
        settings.profileId = profile;
        settings.deviceId = "qa-tv";
        settings.token = "qa-only";
        // Keep catalogue traffic offline. Only the local history has this film.
        shell.setEtherSession(ether::EtherSession([](const auto&) {
            ether::HttpResponse reply;
            reply.status = 503;
            reply.error = ether::HttpError::Status;
            return reply;
        }, settings));
        REQUIRE(shell.etherProfileScope() == "ether|server|family|" + profile);
    };
    switchTo("adult");
    const auto id = "ether-direct|" + shell.etherProfileScope() + "|movie|ed-A|rep-A";
    REQUIRE(media::parseDirectPlaySelector(id));
    auto history = std::make_shared<media::LibraryStore>();
    history->recordCompletion(id, "Midnight Mystery", "ether:movie:ed-A:rep-A",
                              7200'000'000'000, 1000, id);
    shell.setLibrary(history);
    const auto watchedResult = [&]() -> std::string {
        for (const auto& element : shell.snapshot(0, 0).elements) {
            if (element.visible && element.id.starts_with("search-result-") &&
                element.text.find("Midnight Mystery") != std::string::npos &&
                element.text.find("watched") != std::string::npos)
                return element.text;
        }
        return {};
    };
    REQUIRE(shell.openSearch());
    std::string error;
    REQUIRE_MESSAGE(shell.commitSearchText("Midnight", error), error);
    REQUIRE_FALSE(watchedResult().empty());
    REQUIRE(shell.enqueue(ui::RemoteKey::Back));
    shell.step(std::chrono::steady_clock::now());
    REQUIRE(shell.route() == "home");
    switchTo("kids");
    REQUIRE(shell.openSearch());
    const auto* query = ui::findElement(shell.root(), "search-query");
    REQUIRE(query);
    if (!query->text.starts_with("Midnight"))
        REQUIRE_MESSAGE(shell.commitSearchText("Midnight", error), error);
    const auto result = watchedResult();
    CAPTURE(shell.etherProfileScope());
    CAPTURE(result);
    CHECK(result.empty());
}
