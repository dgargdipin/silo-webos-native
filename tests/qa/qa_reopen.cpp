#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include "media/player_session.hpp"
#include "tests/support/scripted_pipeline.hpp"

// qa_tests omits both worker objects. Compile the production implementations
// here until the QA target links them, so close/reopen uses the real worker.
#include "player/io_handoff.cpp"
#include "player/media_io_worker.cpp"

/// Play one movie, press Back, then pick a second movie without restarting Silo.
/// main.cpp keeps the worker but constructs a new PlayerSession for each open.
TEST_CASE("QA Back then Play opens a second movie on the shared media worker") {
    using namespace std::chrono;
    player::MediaIoWorker worker;
    testsupport::VirtualClock clock;
    testsupport::ScriptedPipelineBehavior behavior;
    behavior.inlineLoadCompleted = 1;
    behavior.playingBeforePlayReturns = true;
    behavior.framePerAcceptedVideo = true;

    uint64_t previousAttempt = 0;
    for (const auto* path : {SILO_FIXTURE_DIR "/spike-long-aac.mkv",
                             SILO_FIXTURE_DIR "/spike-clear.mkv"}) {
        media::PlayerSession session(worker,
            std::make_unique<testsupport::ScriptedPipeline>(clock, behavior));
        media::PlaybackRequest request;
        request.source.uri = path;
        std::string error;
        const bool admitted = session.open(request, error);
        CAPTURE(request.source.uri);
        CAPTURE(previousAttempt);
        CAPTURE(session.snapshot().attempt);
        CAPTURE(error);
        REQUIRE(admitted);

        const auto deadline = steady_clock::now() + seconds(5);
        while (!session.snapshot().firstFrameSeen &&
               session.snapshot().phase != media::SessionPhase::Terminal &&
               steady_clock::now() < deadline) {
            session.tick(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
            std::this_thread::sleep_for(milliseconds(1));
        }
        REQUIRE_MESSAGE(session.snapshot().firstFrameSeen, session.snapshot().error);
        previousAttempt = session.snapshot().attempt;
        REQUIRE_MESSAGE(session.stop(error), error);
    }
}
