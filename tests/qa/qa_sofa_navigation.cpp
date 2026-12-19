#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>

#include "media/redact.hpp"
#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "ui/sources_screen.hpp"

/// Miss the first line of the film and use Prev ch to replay the opening.
/// Previous means the last chapter start strictly before the current picture.
TEST_CASE("QA Prev ch restarts the opening chapter after the first line") {
    using ui::RemoteKey;
    constexpr int64_t second = 1'000'000'000;
    ui::PlayerHudModel model;
    model.durationNs = 180 * second;
    model.chapters = player::ChapterNavigation(
        {{0, 60 * second, "Opening"}, {60 * second, 180 * second, "Act One"}},
        *model.durationNs);
    const auto previous = [&](int64_t position) {
        model.positionNs = position;
        ui::PlayerHud hud(model, {});
        REQUIRE(hud.focusedId() == "player-hud-play");
        hud.handleKey(RemoteKey::Right, {});
        hud.handleKey(RemoteKey::Right, {});
        REQUIRE(hud.focusedId() == "player-hud-chapter-prev");
        return hud.handleKey(RemoteKey::Enter, {}).kind;
    };
    using Kind = ui::PlayerHud::Result::Kind;
    REQUIRE(previous(0) == Kind::None);
    REQUIRE(previous(75 * second) == Kind::PrevChapter);
    const auto position = 25 * second;
    const int index = model.chapters->prevIndex(position);
    REQUIRE(model.chapters->jumpTarget(index) == 0);
    const auto command = previous(position);
    CAPTURE(index);
    CAPTURE(command == Kind::None);
    CHECK(command == Kind::PrevChapter);
}

/// Pick the next episode from Sources. The CDN uses one download endpoint
/// and supplies different filenames alongside private signatures.
TEST_CASE("QA Sources distinguishes two episodes before OK starts playback") {
    using ui::RemoteKey;
    const std::string first = "https://cdn.test/download?filename=E01.mkv&sig=QA_ONE";
    const std::string second = "https://cdn.test/download?filename=E02.mkv&sig=QA_TWO";
    REQUIRE(media::displayTitle(first) != media::displayTitle(second));
    media::SourcesModel saved;
    std::string error;
    REQUIRE_MESSAGE(saved.add(first, error), error);
    REQUIRE_MESSAGE(saved.add(second, error), error);
    ui::SourcesScreen screen(saved, {}, true);
    const auto focusedLabel = [&] {
        const auto* row = ui::findElement(screen.root(), screen.focusedId());
        REQUIRE(row);
        REQUIRE(row->visible);
        REQUIRE(row->text.find("QA_") == std::string::npos);
        return row->text;
    };
    const auto one = focusedLabel();
    REQUIRE(saved.selected());
    REQUIRE(saved.selected()->uri == first);
    screen.handleKey(RemoteKey::Down, {});
    const auto two = focusedLabel();
    REQUIRE(screen.handleKey(RemoteKey::Enter, {}) == ui::SourcesScreen::Action::OpenSelected);
    REQUIRE(saved.selected());
    REQUIRE(saved.selected()->uri == second);
    CHECK(one != two);
}

/// Back out five seconds into a verified movie, then return to Home.
/// A Resume promise on the focused card must lead to an actual Resume action.
TEST_CASE("QA Home only promises Resume when Detail can offer it") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    const std::string uri = "https://cdn.test/film.mkv?sig=QA_ONLY";
    constexpr auto strength = media::IdentityStrength::Verified;
    const auto checkOffer = [&](int64_t position) {
        auto library = std::make_shared<media::LibraryStore>();
        library->recordProgress("film", "Film", media::redactUri(uri), strength, position,
                                7200'000'000'000, 1000, media::sourceIdFor(uri));
        ui::FrameTime now{};
        platform::ShellRuntime shell(now);
        shell.setLibrary(library);
        std::string error;
        REQUIRE_MESSAGE(shell.submit(platform::ShellRuntime::CommandOp::AddSource,
                                     RemoteKey::Enter, uri, error) != 0, error);
        shell.step(now += 20ms);
        const bool eligible = platform::Application::shouldOfferResume(strength, false, position);
        if (!eligible && shell.focusedId() != "home-cw-0") return;
        REQUIRE(shell.focusedId() == "home-cw-0");
        const auto label = [&](const char* id) {
            const auto* e = ui::findElement(shell.root(), id);
            REQUIRE(e);
            REQUIRE(e->visible);
            return e->text;
        };
        const auto home = label("home-marquee-meta");
        REQUIRE(shell.enqueue(RemoteKey::Enter));
        shell.step(now += 20ms);
        const auto button = label("detail-play");
        CAPTURE(position);
        CAPTURE(home);
        CAPTURE(button);
        CAPTURE(label("detail-resume"));
        CHECK(button.starts_with("Resume") == eligible);
        if (home.find("Resume") != std::string::npos) CHECK(button.starts_with("Resume"));
    };
    checkOffer(10'000'000'000);
    checkOffer(5'000'000'000);
}
