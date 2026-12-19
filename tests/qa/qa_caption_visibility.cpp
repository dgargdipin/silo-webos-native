#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include "media/sources_model.hpp"
#include "platform/application.hpp"
#include "player/subtitle_service.hpp"
#include "tests/support/scripted_media_io.hpp"

/// Reopen an episode with a remembered SubRip track when the packaged
/// font is unavailable. Warn about the missing captions while the video
/// continues. A manual selection of the same track is the control.
TEST_CASE("QA a missing font during subtitle restoration warns the viewer") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    const std::string uri = "https://cdn.test/Episode.mkv?sig=QA_ONLY";
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/long-mixed.mkv", error), error);
    platform::ProbeFacts probe;
    probe.resourceIdentity = "qa-verified-episode";
    probe.identityStrength = media::IdentityStrength::Verified;
    probe.streams = movie.streams();
    const auto* track = movie.findStream(player::StreamKind::Subtitle);
    REQUIRE(track);
    REQUIRE(track->codecName == "subrip");
    auto library = std::make_shared<media::LibraryStore>();
    media::TrackPreference choice;
    choice.kind = media::TrackKind::Subtitle;
    choice.codec = track->codecName;
    choice.mediaId = probe.resourceIdentity;
    choice.identityStrength = probe.identityStrength;
    choice.sourceId = media::sourceIdFor(uri);
    REQUIRE(library->recordPreference(choice));

    testsupport::ScriptedMediaIo io;
    player::SubtitleService::Config config;
    config.defaultFontPath = SILO_FIXTURE_DIR "/qa-absent.ttf";
    player::SubtitleService service(io, config);
    player::SelectionResult result;
    int requests = 0;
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
        model.durationNs = 120'000'000'000;
        model.positionNs = 2'000'000'000;
        return model;
    };
    binding.selectSubtitle = [&](int index, std::string& reason) {
        REQUIRE(index == track->index);
        ++requests;
        const bool ok = service.select({1, 1, 0}, *track, result);
        reason = result.error;
        return ok;
    };
    binding.subtitleSelection = [&] { return result; };
    ui::FrameTime now{};
    platform::Application app(std::make_unique<platform::ShellRuntime>(now), std::move(binding));
    const auto frame = [&] { app.step(now += 20ms, {true, "qa-window"}); };
    const auto press = [&](RemoteKey key) {
        REQUIRE(app.enqueue(key));
        frame();
    };
    const auto notice = [&] {
        return app.playbackNotice() ? app.playbackNotice()->text : std::string{};
    };
    REQUIRE(app.submit({platform::AppCommand::Kind::AddSource, RemoteKey::Enter, uri}).accepted);
    frame();
    app.setLibrary(library);
    press(RemoteKey::Enter);
    REQUIRE(app.snapshot().state.route == "detail");
    press(RemoteKey::Enter);
    REQUIRE(requests == 1);
    REQUIRE(service.state().error == player::SubtitleError::NoFont);
    REQUIRE(app.hud());
    auto restored = notice();
    for (int i = 0; i < 50; ++i) {
        frame();
        if (!notice().empty()) restored = notice();
    }
    REQUIRE(app.snapshot().playerOwnsSurface);
    for (int i = 0; i < 3; ++i) press(RemoteKey::Right);
    REQUIRE(app.hud()->focusedId() == "player-hud-subtitles");
    press(RemoteKey::Enter);
    REQUIRE(app.hud()->trackMenu());
    press(RemoteKey::Down);
    press(RemoteKey::Enter);
    REQUIRE(requests == 2);
    const auto manual = notice();
    CAPTURE(result.error);
    CAPTURE(manual);
    CAPTURE(restored);
    REQUIRE(manual.find("font") != std::string::npos);
    CHECK(restored.find("font") != std::string::npos);
}

/// A cropped recording cuts off a bottom caption. Only its transparent
/// top padding fits on screen. Do not count this as a rendered line.
TEST_CASE("QA a clipped bitmap needs visible ink before counting a subtitle render") {
    player::SubtitleCompositor compositor;
    player::SubtitleError error{};
    std::string detail;
    REQUIRE_MESSAGE(compositor.open({.canvasWidth = 1920, .canvasHeight = 800,
                                     .sourceWidth = 1920, .sourceHeight = 800},
                                    error, detail), detail);
    player::SubtitleBitmapRect cue;
    cue.x = 810;
    cue.y = 740;
    cue.w = 300;
    cue.h = 48;
    cue.startMs = 1000;
    cue.durationMs = 2000;
    cue.rgba.resize(cue.w * cue.h * 4);
    for (int y = 8; y < 40; ++y)
        for (int x = 20; x < 280; ++x)
            cue.rgba[(y * cue.w + x) * 4 + 3] = 255;
    REQUIRE_MESSAGE(compositor.addBitmapCue(cue, error, detail), detail);
    const auto control = compositor.render(2'000'000'000);
    REQUIRE(control.visible);
    REQUIRE(control.rgba.at((8 * cue.w + 20) * 4 + 3) == 255);
    cue.startMs = 4000;
    cue.y = 792;
    REQUIRE_MESSAGE(compositor.addBitmapCue(cue, error, detail), detail);
    const auto clipped = compositor.render(5'000'000'000);
    int opaque = 0;
    for (size_t i = 3; i < clipped.rgba.size(); i += 4)
        if (clipped.rgba[i] != 0) ++opaque;
    REQUIRE(opaque == 0);
    CAPTURE(opaque);
    CAPTURE(clipped.height);
    CHECK_FALSE(clipped.visible);
    CHECK(clipped.renderSerial == control.renderSerial);
}
