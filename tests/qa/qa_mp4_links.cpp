#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include <httplib/httplib.h>
#include <nlohmann/json.hpp>
extern "C" {
#include <libavutil/intreadwrite.h>
}

#include "platform/playback_evidence.hpp"
#include "player/media_io_worker.hpp"
#include "tests/support/scripted_pipeline.hpp"

namespace {
constexpr auto path = SILO_FIXTURE_DIR "/dv-p81.mp4";

struct MovieLink {
    std::string movie;
    httplib::Server server;
    std::jthread listener;

    std::string serve(bool changeValidator) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        REQUIRE(file.good());
        const auto size = static_cast<size_t>(file.tellg());
        REQUIRE(size > 2 * 1024 * 1024);
        // Keep a full window available at the trailing moov for httplib.
        movie.resize(size + 2 * 1024 * 1024);
        file.seekg(0);
        REQUIRE(file.read(movie.data(), size).good());
        AV_WB32(movie.data() + size, movie.size() - size);
        movie.replace(size + 4, 4, "free");
        if (!changeValidator) {
            // Simulate a remuxer which only copied the standard HEVC boxes.
            const auto config = movie.rfind("dvvC");
            REQUIRE(config != std::string::npos);
            REQUIRE(config > movie.rfind("moov"));
            movie.replace(config, 4, "free");
        }
        server.Get("/film.mp4", [this, changeValidator](const auto& req, auto& res) {
            const bool first = req.get_header_value("Range").starts_with("bytes=0-");
            res.set_header("ETag", changeValidator && !first ? "\"QA_NEW_TAG\"" : "\"QA_OLD_TAG\"");
            res.set_content_provider(movie.size(), "video/mp4",
                [this](size_t offset, size_t count, httplib::DataSink& sink) {
                    return sink.write(movie.data() + offset, count);
                });
        });
        const int port = server.bind_to_any_port("127.0.0.1");
        REQUIRE(port > 0);
        listener = std::jthread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
        return "http://127.0.0.1:" + std::to_string(port) + "/film.mp4?sig=QA_SIGNED";
    }
    ~MovieLink() { server.stop(); }
};

std::string openingRpu(player::Demuxer& movie) {
    player::Packet picture;
    while (movie.readNext(picture) && picture.kind != player::StreamKind::Video) {}
    REQUIRE(picture.kind == player::StreamKind::Video);
    REQUIRE(picture.data);
    const auto& data = *picture.data;
    for (size_t pos = 0; pos + 4 <= data.size();) {
        const auto length = AV_RB32(data.data() + pos);
        pos += 4;
        REQUIRE(length >= 2);
        REQUIRE(length <= data.size() - pos);
        if (((data[pos] >> 1) & 63) == 62) return data.substr(pos, length);
        pos += length;
    }
    return {};
}
} // namespace

/// Play a remux whose MP4 writer omitted the Dolby Vision configuration box
/// but kept the HEVC pictures and RPUs. Refuse ambiguous DV or signal it.
TEST_CASE("QA an in-band Dolby Vision RPU cannot silently take the plain HDR route") {
    player::Demuxer original;
    std::string error;
    REQUIRE_MESSAGE(original.open(path, error), error);
    REQUIRE(player::planPlaybackRoute(original).dolbyProfile == 8);
    const auto rpu = openingRpu(original);
    REQUIRE_FALSE(rpu.empty());

    MovieLink link;
    player::Demuxer remux;
    REQUIRE_MESSAGE(remux.openUrl(link.serve(false), error), error);
    REQUIRE(openingRpu(remux) == rpu);
    const auto plan = player::planPlaybackRoute(remux);
    CAPTURE(rpu.size());
    CAPTURE(plan.videoCodec);
    CAPTURE(plan.hdr.colorTransfer);
    CAPTURE(plan.playable());
    if (plan.playable()) CHECK(plan.dolbyProfile == 8);
    else CHECK_FALSE(plan.error.empty());
}

/// A CDN replaces the MP4 between the opening read and the trailing index.
/// The failure report shared by the viewer must keep both raw ETags private.
TEST_CASE("QA changed MP4 validators stay out of playback failure evidence") {
    using namespace std::chrono;
    MovieLink link;
    media::PlaybackRequest request;
    request.source.uri = link.serve(true);
    player::MediaIoWorker worker;
    testsupport::VirtualClock clock(duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count());
    media::PlayerSession session(worker, std::make_unique<testsupport::ScriptedPipeline>(clock));
    std::string error;
    REQUIRE_MESSAGE(session.open(request, error), error);
    const auto until = steady_clock::now() + seconds(5);
    while (session.snapshot().phase != media::SessionPhase::Terminal && steady_clock::now() < until) {
        std::this_thread::sleep_for(milliseconds(2));
        session.tick(clock.advance(2'000'000));
    }
    REQUIRE(session.snapshot().outcome == media::SessionOutcome::Failed);
    const auto evidence = nlohmann::json::parse(platform::playbackEvidenceJson(
        session.snapshot(), session.route(), session.pipelineStats(), {}));
    const auto message = evidence.at("session").at("error").get<std::string>();
    CAPTURE(message);
    REQUIRE_FALSE(message.empty());
    CHECK(message.find("QA_SIGNED") == std::string::npos);
    CHECK(message.find("QA_OLD_TAG") == std::string::npos);
    CHECK(message.find("QA_NEW_TAG") == std::string::npos);
}
#endif
