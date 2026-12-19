#include <doctest.h>

#include <string>

#include <nlohmann/json.hpp>
extern "C" {
#include <libavutil/pixfmt.h>
}

#include "media/redact.hpp"
#include "platform/application.hpp"
#include "platform/playback_evidence.hpp"

/// A partial AAC header identifies the codec but not the channel count.
/// A failed probe must not tell the viewer this TV cannot play AAC.
TEST_CASE("QA missing AAC channels cannot establish a TV codec limitation") {
    player::StreamInfo video;
    video.kind = player::StreamKind::Video;
    video.index = 0;
    video.codecName = "h264";
    video.width = 1920;
    video.height = 1080;
    player::StreamInfo aac;
    aac.kind = player::StreamKind::Audio;
    aac.index = 1;
    aac.codecName = "aac";
    aac.profile = 1;
    aac.sampleRate = 48000;
    aac.channels = 2;
    REQUIRE(player::planPlaybackRoute({video, aac}, 0).playable());
    aac.channels = 0;
    const auto plan = player::planPlaybackRoute({video, aac}, 0);
    REQUIRE_FALSE(plan.playable());
    REQUIRE(plan.audioCandidates.size() == 1);
    const auto reason = platform::Application::audioRefusalText(plan.error, plan.audioCandidates);
    CAPTURE(plan.error);
    CAPTURE(reason);
    CHECK_FALSE(reason.empty());
    CHECK(reason.find("not supported by this TV") == std::string::npos);
}

/// Play a remux with reported light levels and BT.2020 colour but no
/// transfer characteristic. Preserve that uncertainty in the HDR declaration.
TEST_CASE("QA an unknown transfer with content light metadata stays unknown") {
    player::StreamInfo film;
    film.index = 0;
    film.kind = player::StreamKind::Video;
    film.codecName = "hevc";
    film.width = 3840;
    film.height = 2160;
    film.colorPrimaries = AVCOL_PRI_BT2020;
    film.colorSpace = AVCOL_SPC_BT2020_NCL;
    film.colorTransfer = AVCOL_TRC_UNSPECIFIED;
    film.hasContentLight = true;
    film.maxCLL = 1000;
    film.maxFALL = 400;
    const auto plan = player::planPlaybackRoute({film}, 0);
    if (!plan.playable()) {
        CHECK_FALSE(plan.error.empty());
        return;
    }
    const auto evidence = nlohmann::json::parse(platform::playbackEvidenceJson({}, plan, {}, {}));
    const auto reported = evidence.at("video").at("hdrType");
    CAPTURE(reported.dump());
    CHECK(reported.is_null());
    const auto payload = player::buildHdrInfoPayload(plan.hdr);
    CAPTURE(payload);
    const auto wire = nlohmann::json::parse(payload);
    REQUIRE(wire.at("sei").at("maxContentLightLevel") == 1000);
    REQUIRE(wire.at("sei").at("maxPicAverageLightLevel") == 400);
    CHECK_FALSE(wire.at("vui").contains("transferCharacteristics"));
    if (wire.contains("hdrType") && !wire.at("hdrType").is_null())
        CHECK(wire.at("hdrType") == "unknown");
}

/// Share a failed-open report for a signed object whose title includes
/// an apostrophe. The filename must not terminate URL scrubbing early.
TEST_CASE("QA an apostrophe in a film title keeps the AWS signature private") {
    const std::string uri = "https://cdn.test/Director's.Cut.mkv?X-Amz-Signature=QA_SIGNED";
    REQUIRE(media::redactUri(uri).find("QA_SIGNED") == std::string::npos);
    media::SessionSnapshot session;
    session.error = "open failed for " + uri + " (HTTP 403)";
    const auto evidence = nlohmann::json::parse(platform::playbackEvidenceJson(session, {}, {}, {}));
    const auto line = evidence.at("session").at("error").get<std::string>();
    REQUIRE(line.find("403") != std::string::npos);
    CAPTURE(line);
    CHECK(line.find("QA_SIGNED") == std::string::npos);
}
