#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/defs.h>
}

#include "media/sources_model.hpp"
#include "platform/application.hpp"

namespace {
using ui::RemoteKey;
constexpr int64_t second = 1'000'000'000;
const std::string uri = "https://cdn.test/current.mkv?sig=QA_ONLY";

struct MovieRemote {
    ui::FrameTime now{};
    platform::ProbeFacts probe;
    std::shared_ptr<media::LibraryStore> library = std::make_shared<media::LibraryStore>();
    std::vector<int64_t> starts;
    std::vector<int64_t> chapterSeeks;
    ui::PlayerHudModel hudModel;
    int probes = 0;
    std::unique_ptr<platform::Application> app;

    MovieRemote() {
        platform::PlayerBinding binding;
        binding.open = [](const auto& link, const auto&, auto&) {
            REQUIRE(link == uri);
            return platform::PlayerBinding::OpenState::Probing;
        };
        binding.poll = [](auto&) { return platform::PlayerBinding::OpenState::AwaitingStartDecision; };
        binding.probe = [this] {
            ++probes;
            return probe;
        };
        binding.resumeFacts = [this](const auto&) {
            platform::ResumeFacts facts;
            facts.identity = probe.resourceIdentity;
            if (const auto* saved = library->find(facts.identity)) {
                facts.positionNs = saved->positionNs;
                facts.identityStrength = saved->identityStrength;
                facts.watched = saved->watched;
            }
            return facts;
        };
        binding.start = [this](int64_t start, int, auto&) {
            starts.push_back(start);
            return true;
        };
        binding.stop = [](const auto&, auto&) { return true; };
        binding.active = [] { return true; };
        binding.hudModel = [this] { return hudModel; };
        binding.seekTo = [this](int64_t target, auto&) {
            chapterSeeks.push_back(target);
            return true;
        };
        binding.seekChapter = [this](int index, auto&) {
            REQUIRE(probe.chapters);
            chapterSeeks.push_back(probe.chapters->jumpTarget(index));
            return true;
        };
        app = std::make_unique<platform::Application>(
            std::make_unique<platform::ShellRuntime>(now), std::move(binding));
        REQUIRE(app->submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
        frame();
    }
    void frame() { app->step(now += std::chrono::milliseconds(20), {true, "qa-window"}); }
    void press(RemoteKey key) {
        REQUIRE(app->enqueue(key));
        frame();
    }
};
} // namespace

/// Choose Start Over on last night's Continue Watching card. The same
/// download link may now resolve to a different verified film.
TEST_CASE("QA Start Over on a saved film cannot start a replacement download") {
    for (const std::string identity : {"film-A", "film-B"}) {
        MovieRemote movie;
        movie.library->recordProgress("film-A", "Opening Night", uri,
            media::IdentityStrength::Verified, 900 * second, 7200 * second, 1000,
            media::sourceIdFor(uri));
        movie.probe.identityStrength = media::IdentityStrength::Verified;
        movie.probe.resourceIdentity = identity;
        movie.app->setLibrary(movie.library);
        REQUIRE(movie.app->snapshot().state.focusedElement == "home-cw-0");
        movie.press(RemoteKey::Enter);
        REQUIRE(movie.app->snapshot().state.focusedElement == "detail-play");
        const auto detail = movie.app->snapshot().state;
        std::string title;
        for (const auto& element : detail.elements)
            if (element.id == "detail-title" && element.visible) title = element.text;
        REQUIRE(title == "Opening Night");
        movie.press(RemoteKey::Right);
        const auto shown = movie.app->snapshot().state.focusedElement;
        REQUIRE(shown == "detail-start-over");
        movie.press(RemoteKey::Enter);
        movie.frame();
        REQUIRE(movie.probes == 1);
        CAPTURE(shown);
        CAPTURE(identity);
        CAPTURE(movie.app->snapshot().state.resume.identityKnown);
        const auto startNs = movie.starts.empty() ? -1 : movie.starts.front();
        CAPTURE(title);
        CAPTURE(startNs);
        if (identity == "film-A") REQUIRE(movie.starts == std::vector<int64_t>{0});
        else CHECK(movie.starts.size() == 0);
    }
}

/// A trimmed film still lists the removed Credits. Open Chapters at
/// 1:15, move down from Finale and press OK. No seek may target EOF.
TEST_CASE("QA the Chapters list cannot seek to deleted credits") {
    enum class DurationArrival { Initial, OneFrameBeforeOk, WithOk };
    for (const auto arrival : {DurationArrival::Initial, DurationArrival::OneFrameBeforeOk,
                               DurationArrival::WithOk}) {
        CAPTURE(static_cast<int>(arrival));
        MovieRemote movie;
        movie.hudModel.positionNs = 75 * second;
        movie.hudModel.durationNs = (arrival == DurationArrival::Initial ? 90 : 180) * second;
        movie.probe.chapters = std::make_shared<const player::ChapterNavigation>(
            std::vector<player::Chapter>{{0, 60 * second, "Opening"},
                                        {60 * second, 120 * second, "Finale"},
                                        {120 * second, 180 * second, "Credits"}},
            *movie.hudModel.durationNs);
        REQUIRE(movie.app->submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri})
                    .accepted);
        movie.frame();
        movie.frame();
        const auto* hud = movie.app->hud();
        REQUIRE(hud);
        for (int i = 0; i < 5 && hud->focusedId() != "player-hud-chapters"; ++i)
            movie.press(RemoteKey::Right);
        REQUIRE(hud->focusedId() == "player-hud-chapters");
        movie.press(RemoteKey::Enter);
        REQUIRE(hud->chapterMenu());
        REQUIRE(hud->chapterMenu()->focusedIndex() == 1);
        movie.press(RemoteKey::Down);
        REQUIRE(hud->chapterMenu());
        if (arrival != DurationArrival::Initial) {
            REQUIRE(hud->chapterMenu()->focusedIndex() == 2);
            movie.hudModel.durationNs = 120 * second; // stale Credits is now exactly EOF
            if (arrival == DurationArrival::OneFrameBeforeOk) movie.frame();
            REQUIRE(hud->chapterMenu()->focusedIndex() == 2);
            movie.press(RemoteKey::Enter);
            CHECK(movie.chapterSeeks.empty());
        } else {
            // No deleted row was shown. The real Finale remains selectable.
            REQUIRE(hud->chapterMenu()->focusedIndex() == 1);
            CHECK(ui::findElement(hud->chapterMenu()->root(), "chapter-menu-row-2") == nullptr);
            movie.press(RemoteKey::Enter);
            CHECK(movie.chapterSeeks == std::vector<int64_t>{60 * second});
        }
        CHECK(hud->chapterMenu() == nullptr);
    }
}

/// A concert requires an audio choice because its default is TrueHD.
/// Distinguish the English lossless DTS-HD MA mix from the English DTS
/// compatibility mix before the viewer commits to either one.
TEST_CASE("QA the startup chooser distinguishes DTS-HD MA from core DTS") {
    MovieRemote movie;
    player::Demuxer concert;
    std::string error;
    REQUIRE_MESSAGE(concert.open(SILO_FIXTURE_DIR "/spike-truehd.mkv", error), error);
    auto& probe = movie.probe;
    probe.streams = concert.streams();
    for (const int profile : {AV_PROFILE_DTS, AV_PROFILE_DTS_HD_MA}) {
        player::StreamInfo mix;
        mix.kind = player::StreamKind::Audio;
        mix.index = static_cast<int>(probe.streams.size());
        mix.codecName = "dts";
        mix.language = "eng";
        mix.channels = 6;
        mix.sampleRate = 48000;
        mix.profile = profile;
        probe.streams.push_back(mix);
    }
    const auto plan = player::planPlaybackRoute(probe.streams, concert.durationNs());
    REQUIRE(plan.disposition == player::RouteDisposition::AudioChoiceRequired);
    probe.audioChoiceRequired = true;
    movie.press(RemoteKey::Enter);
    REQUIRE(movie.app->snapshot().state.focusedElement == "detail-play");
    movie.press(RemoteKey::Enter);
    movie.frame();
    REQUIRE(movie.starts.empty());
    REQUIRE(movie.app->hud());
    const auto* menu = movie.app->hud()->trackMenu();
    REQUIRE(menu);
    REQUIRE(menu->model().rows.size() == 3);
    const auto* core = ui::findElement(menu->root(), "track-row-1");
    const auto* master = ui::findElement(menu->root(), "track-row-2");
    REQUIRE(core);
    REQUIRE(master);
    REQUIRE(core->focusable);
    REQUIRE(master->focusable);
    CAPTURE(probe.streams.at(menu->model().rows[1].streamIndex).profile);
    CAPTURE(probe.streams.at(menu->model().rows[2].streamIndex).profile);
    CHECK(core->text != master->text);
}
