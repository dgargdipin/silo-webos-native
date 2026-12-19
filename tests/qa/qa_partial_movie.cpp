#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include <httplib/httplib.h>

#include "media/player_session.hpp"
#include "platform/application.hpp"
#include "player/media_io_worker.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// A cached download contains only the first 2 MiB of a two-minute MKV.
/// All returned ranges are complete, but the movie ends before its midpoint.
/// Finishing those bytes must not mark the entire movie watched.
TEST_CASE("QA a partial MKV download cannot retire the movie as watched") {
    using namespace std::chrono;
    std::ifstream file(SILO_FIXTURE_DIR "/long-mixed.mkv", std::ios::binary);
    std::string partial(2 * 1024 * 1024, '\0');
    REQUIRE(file.read(partial.data(), partial.size()).good());
    REQUIRE(file.peek() != EOF);
    httplib::Server server;
    server.Get("/film.mkv", [&](const auto&, auto& response) {
        response.set_header("ETag", "\"qa-partial\"");
        response.set_content(partial, "video/x-matroska");
    });
    const auto port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();
    player::MediaIoWorker worker;
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{.inlineLoadCompleted = 1,
            .inlineEndOfStreams = 1, .playingBeforePlayReturns = true,
            .framePerAcceptedVideo = true});
    media::PlayerSession session(worker, std::move(pipeline));
    media::PlaybackRequest req;
    req.source.uri = "http://127.0.0.1:" + std::to_string(port) + "/film.mkv?sig=QA_ONLY";
    std::string error;
    REQUIRE_MESSAGE(session.open(req, error), error);
    const auto deadline = steady_clock::now() + 8s;
    while (session.snapshot().phase != media::SessionPhase::Terminal &&
           steady_clock::now() < deadline) {
        session.tick(clock.advance(20'000'000));
        std::this_thread::sleep_for(1ms);
    }
    const auto result = session.snapshot();
    CAPTURE(result.error);
    REQUIRE(result.phase == media::SessionPhase::Terminal);
    REQUIRE_MESSAGE(session.stop(error, result.outcome), error);
    if (result.outcome == media::SessionOutcome::Failed) {
        CHECK_FALSE(result.error.empty());
        return;
    }
    REQUIRE(session.inventory());
    REQUIRE(session.inventory()->identityStrength == media::IdentityStrength::Verified);
    REQUIRE(result.positionVerified);
    REQUIRE(result.positionNs > 0);
    REQUIRE(result.durationNs > 2 * result.positionNs);
    const bool naturalEnd = result.outcome == media::SessionOutcome::NaturalEnd;
    CAPTURE(result.positionNs);
    CAPTURE(result.durationNs);
    CAPTURE(naturalEnd);
    CHECK_FALSE(platform::Application::shouldRetireProgress(
        result.positionNs, result.durationNs, naturalEnd));
}
#endif
