#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>

#include "platform/shell_runtime.hpp"
#include "player/playback_core.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// On Home, Back opens Exit Silo with Cancel focused. A stray Down and
/// OK arrive together before the TV has shown Exit as the selected action.
TEST_CASE("QA Exit cannot be confirmed while Cancel is still displayed") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    ui::FrameTime now{};
    platform::ShellRuntime shell(now);
    REQUIRE(shell.enqueue(RemoteKey::Back));
    shell.step(now += 20ms);
    REQUIRE(shell.exitConfirmationPending());
    const auto shown = shell.focusedId();
    REQUIRE(shown == "exit-confirm-cancel");
    const auto* cancel = ui::findElement(shell.root(), shown);
    REQUIRE(cancel);
    REQUIRE(cancel->visible);
    REQUIRE(cancel->text == "Cancel");
    REQUIRE(shell.enqueue(RemoteKey::Down));
    REQUIRE(shell.enqueue(RemoteKey::Enter));
    shell.step(now += 200ms);
    CAPTURE(shown);
    CAPTURE(shell.exitConfirmationPending());
    CHECK_FALSE(shell.exitConfirmed());
}

/// Tap Pause, then Play 200 ms later on a slow TV. The two transport
/// callbacks arrive in order, both after Play returned. The viewer should
/// see the next queued picture without having to toggle Pause a second time.
TEST_CASE("QA quick Play survives a delayed PAUSED followed by PLAYING") {
    using player::CallbackEvent;
    player::Demuxer movie;
    std::string error;
    REQUIRE_MESSAGE(movie.open(SILO_FIXTURE_DIR "/spike-long-aac.mkv", error), error);
    auto inventory = std::make_shared<player::OpenedMedia>();
    inventory->streams = movie.streams();
    inventory->durationNs = movie.durationNs();
    for (bool delayed : {false, true}) {
        testsupport::VirtualClock clock;
        testsupport::ScriptedMediaIo io;
        testsupport::ScriptedPipeline pipe(clock, {.inlineLoadCompleted = 1,
                                                   .framePerAcceptedVideo = true});
        player::PlaybackCore core(io, {1, 1}, inventory, pipe,
                                  {.clockNs = [&] { return clock.nowNs(); }});
        const auto tick = [&] { core.tick(clock.advance(20'000'000)); };
        const auto callback = [&](CallbackEvent event) {
            pipe.schedule({clock.nowNs(), 1, event});
            REQUIRE(pipe.deliverDue() == 1);
        };
        REQUIRE_MESSAGE(core.start({}, error), error);
        REQUIRE(io.selection);
        REQUIRE(io.selection->audio >= 0);
        const int video = io.selection->video;
        callback(CallbackEvent::Playing);
        io.pushVideo(video, 0);
        tick();
        tick();
        REQUIRE(core.snapshot().hasVerifiedPosition);
        REQUIRE_MESSAGE(core.pause(error), error);
        if (!delayed) callback(CallbackEvent::Paused);
        for (int i = 0; i < 10; ++i) tick();
        REQUIRE_MESSAGE(core.resume(error), error);
        if (delayed) callback(CallbackEvent::Paused);
        callback(CallbackEvent::Playing);
        io.pushVideo(video, 40'000'000);
        io.pushAudio(io.selection->audio, 40'000'000);
        for (int i = 0; i < 1000 && core.snapshot().fedVideo < 2 &&
                             core.snapshot().state != player::CoreState::Failed; ++i)
            tick();
        CAPTURE(delayed);
        CAPTURE(pipe.plays());
        CAPTURE(pipe.stats().playingCallbacks);
        CAPTURE(pipe.stats().feedReady);
        CAPTURE(io.packetCount());
        CAPTURE(core.snapshot().error);
        CHECK(core.snapshot().fedVideo == 2);
    }
}
