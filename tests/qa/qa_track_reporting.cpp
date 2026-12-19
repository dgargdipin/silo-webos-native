#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>
extern "C" {
#include <libavcodec/avcodec.h>
}

#include "platform/application.hpp"

/// Play an AAC broadcast recording with known rate and channel count but
/// no profile from the probe. Never turn FFmpeg's unknown sentinel into
/// a numeric AAC profile in the options supplied to Starfish.
TEST_CASE("QA an unknown AAC profile stays unspecified in BUFFERSTREAM options") {
    player::StreamInfo track;
    track.kind = player::StreamKind::Audio;
    track.index = 1;
    track.codecName = "aac";
    track.channels = 2;
    track.sampleRate = 48000;
    track.profile = AV_PROFILE_AAC_LOW;
    const auto control = player::buildNativeAudioRoute(track);
    REQUIRE_MESSAGE(control.supported, control.reason);
    REQUIRE(nlohmann::json::parse(control.route.optInfoJson).at("aacInfo").at("profile") == 2);

    track.profile = AV_PROFILE_UNKNOWN;
    const auto result = player::buildNativeAudioRoute(track);
    if (!result.supported) {
        CHECK_FALSE(result.reason.empty());
        return;
    }
    const auto info = nlohmann::json::parse(result.route.optInfoJson).at("aacInfo");
    REQUIRE(info.at("channels") == 2);
    REQUIRE(info.at("frequency") == 48);
    CAPTURE(track.profile);
    CAPTURE(info.dump());
    if (info.contains("profile")) CHECK(info.at("profile").is_null());
}

/// With English subtitles active, try French, get an immediate refusal,
/// then reopen Subtitles. There is no outstanding switch to wait for.
TEST_CASE("QA the subtitle menu clears pending after a refused language change") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    platform::ProbeFacts probe;
    player::StreamInfo video;
    video.index = 0;
    video.kind = player::StreamKind::Video;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    probe.streams.push_back(video);
    for (const char* language : {"eng", "fra"}) {
        player::StreamInfo track;
        track.index = static_cast<int>(probe.streams.size());
        track.kind = player::StreamKind::Subtitle;
        track.language = language;
        track.codecName = "subrip";
        probe.streams.push_back(track);
    }
    player::SelectionResult selection{.requested = 1, .applied = 1, .revision = 1,
                                      .appliedKnown = true};
    platform::PlayerBinding binding;
    binding.open = [](const auto&, const auto&, auto&) {
        return platform::PlayerBinding::OpenState::AwaitingStartDecision;
    };
    binding.probe = [&] { return probe; };
    binding.start = [](int64_t, int, auto&) { return true; };
    binding.active = [] { return true; };
    binding.playingObserved = [] { return true; };
    binding.hudModel = [] {
        ui::PlayerHudModel model;
        model.positionNs = 75'000'000'000;
        model.durationNs = 600'000'000'000;
        return model;
    };
    binding.subtitleSelection = [&] { return selection; };
    binding.selectSubtitle = [&](int index, std::string& error) {
        // SubtitleService::admitSelection retains the previous applied
        // stream and records the refused request and its reason.
        selection.requested = index;
        selection.error = error = "media producer refused the subtitle selection";
        return false;
    };
    ui::FrameTime now{};
    platform::Application app(std::make_unique<platform::ShellRuntime>(now), std::move(binding));
    const auto frame = [&] { app.step(now += 20ms, {true, "qa-window"}); };
    const auto press = [&](RemoteKey key) {
        REQUIRE(app.enqueue(key));
        frame();
    };
    const std::string uri = "https://cdn.test/film.mkv";
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
    frame();
    REQUIRE(app.submit({platform::AppCommand::Kind::OpenSource, RemoteKey::Enter, uri}).accepted);
    frame();
    REQUIRE(app.hud());
    press(RemoteKey::Right);
    press(RemoteKey::Right);
    REQUIRE(app.hud()->focusedId() == "player-hud-subtitles");
    press(RemoteKey::Enter);
    REQUIRE(app.hud()->trackMenu());
    REQUIRE(app.hud()->trackMenu()->focusedRow() == 1);
    press(RemoteKey::Down);
    press(RemoteKey::Enter);
    REQUIRE(selection.requested == 2);
    REQUIRE_FALSE(selection.error.empty());
    now += 3s;
    press(RemoteKey::Enter);
    const auto* menu = app.hud()->trackMenu();
    REQUIRE(menu);
    REQUIRE(menu->model().activeIndex == 0);
    const auto* french = ui::findElement(menu->root(), "track-row-2");
    REQUIRE(french);
    REQUIRE(french->visible);
    CAPTURE(selection.error);
    CAPTURE(french->text);
    CHECK(menu->model().pendingIndex == -1);
    CHECK(french->text.find(ui::TrackMenu::kPendingMarker) == std::string::npos);
}
