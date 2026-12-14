#include <doctest.h>

#include <memory>
#include <string>

#include "media/player_session.hpp"
#include "tests/support/scripted_media_io.hpp"
#include "tests/support/scripted_pipeline.hpp"

/// Pick French on the bilingual original, then accept the 20-second resume
/// offer without changing language. The producer must still prepare French.
TEST_CASE("QA accepting Resume keeps the explicitly planned French track") {
    media::PlaybackRequest request;
    request.source.uri = SILO_FIXTURE_DIR "/dual-audio.mkv";
    std::string error;
    player::Demuxer fixture;
    REQUIRE_MESSAGE(fixture.open(request.source.uri, error), error);
    testsupport::ScriptedMediaIo io;
    io.inventory = std::make_shared<player::OpenedMedia>();
    io.inventory->streams = fixture.streams();
    io.inventory->durationNs = fixture.durationNs();
    int french = -1;
    for (const auto& stream : fixture.streams())
        if (stream.kind == player::StreamKind::Audio && stream.language == "fra")
            french = stream.index;
    REQUIRE(french >= 0);
    constexpr int64_t resumeNs = 20'000'000'000;
    REQUIRE(fixture.durationNs() > resumeNs);

    testsupport::VirtualClock clock;
    media::PlayerSession session(io, std::make_unique<testsupport::ScriptedPipeline>(clock),
                                 {.awaitStartDecision = true});
    REQUIRE_MESSAGE(session.openWithAudio(request, french, error), error);
    session.tick(clock.advance(20'000'000));
    REQUIRE(session.snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    REQUIRE(session.snapshot().audioStream == french);
    REQUIRE_MESSAGE(session.continueOpen(resumeNs), session.snapshot().error);
    REQUIRE(io.selection.has_value());
    REQUIRE(io.selection->startNs == resumeNs);
    std::string preparedLanguage;
    for (const auto& stream : fixture.streams())
        if (stream.index == io.selection->audio) preparedLanguage = stream.language;
    CAPTURE(io.opens);
    CAPTURE(preparedLanguage);
    CAPTURE(session.snapshot().audioStream);
    CHECK(io.selection->audio == french);
}
