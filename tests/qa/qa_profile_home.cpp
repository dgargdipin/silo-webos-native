#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>

#include "ether/session.hpp"
#include "platform/shell_runtime.hpp"

/// A family shares the TV. After switching profiles the first Home
/// preview should resume the child's film without exposing the newer
/// adult checkpoint, even while the Ether catalogue is offline.
TEST_CASE("QA Continue Watching scopes the first Home preview to the Ether viewer") {
    platform::ShellRuntime shell({});
    auto library = std::make_shared<media::LibraryStore>();
    const auto switchTo = [&](const std::string& profile) {
        ether::EtherSettings settings;
        settings.baseUrl = "https://ether.test";
        settings.serverId = "server";
        settings.accountId = "family";
        settings.profileId = profile;
        settings.deviceId = "qa-tv";
        settings.token = "qa-only";
        shell.setEtherSession(ether::EtherSession([](const auto&) {
            ether::HttpResponse reply;
            reply.status = 503;
            reply.error = ether::HttpError::Status;
            return reply;
        }, settings));
        shell.step(std::chrono::steady_clock::now());
        REQUIRE(shell.etherProfileScope() == "ether|server|family|" + profile);
    };
    const auto save = [&](const std::string& profile, const std::string& item,
                          const std::string& title, int minutes, int updated) {
        const auto id = "ether-direct|ether|server|family|" + profile + "|" + item + "|ed|rep";
        REQUIRE(media::parseDirectPlaySelector(id));
        library->recordProgress(id, title, "ether:" + item + ":ed:rep",
                                media::IdentityStrength::Verified, minutes * 60'000'000'000LL,
                                7200'000'000'000, updated, id);
    };
    save("kids", "movie1", "Space Camp", 15, 1000);
    save("adult", "movie2", "Midnight Mystery", 45, 2000);
    switchTo("adult");
    shell.setLibrary(library);
    const auto label = [&](const char* id) {
        const auto* element = ui::findElement(shell.root(), id);
        return element && element->visible ? element->text : std::string{};
    };
    REQUIRE(label("home-marquee-title") == "Midnight Mystery");
    switchTo("kids");
    REQUIRE(shell.route() == "home");
    const auto title = label("home-marquee-title");
    CAPTURE(shell.etherProfileScope());
    CAPTURE(shell.focusedId());
    CAPTURE(label("home-marquee-meta"));
    CHECK(title == "Space Camp");
    for (const auto& element : shell.snapshot(0, 0).elements) {
        if (!element.visible) continue;
        CAPTURE(element.id);
        CHECK(element.text.find("Midnight Mystery") == std::string::npos);
    }
}
