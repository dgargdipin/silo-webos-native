// Production-direct-play playback boundary: grant expectations travel
// privately into PlayerSession -> MediaIo options (Strict forced), evidence
// stages Selected -> Bytes verified -> Playing, and only Playing permits the
// "Direct Play - Original file" claim. No raw URL/validator/handle ever leaves.
#include <doctest.h>

#include <string>

#include <nlohmann/json.hpp>

#include "../support/scripted_media_io.hpp"
#include "../support/scripted_pipeline.hpp"
#include "../support/virtual_clock.hpp"
#include "media/player_session.hpp"
#include "platform/playback_evidence.hpp"

namespace {

using nlohmann::json;

media::DirectPlayBinding binding(const std::string& uri = "https://media.example/file?sig=URL-SECRET") {
    media::DirectPlayBinding out;
    out.revision = 1;
    out.scopeKey = "server-1|account-1|profile-a";
    out.itemId = "12345";
    out.selection = "explicit";
    out.fileId = "9001";
    out.editionId = "ed_1";
    out.representationId = "rep_1";
    out.byteLength = 4096;
    out.contentEncoding = "identity";
    out.etagFingerprint = "0123456789abcdef";
    out.grantId = "g_opaque";
    out.grantGeneration = 1;
    out.mediaUrl = uri;
    out.strongEtag = "\"RAW-ETAG-SECRET\"";
    out.renewalHandle = "rh_RAW_HANDLE_SECRET";
    out.expiresAt = "2026-12-15T20:15:00Z";
    out.serverTime = "2026-12-15T20:00:00Z";
    return out;
}

std::shared_ptr<player::OpenedMedia> inventory(bool verified) {
    auto opened = std::make_shared<player::OpenedMedia>();
    player::StreamInfo video;
    video.index = 0;
    video.kind = player::StreamKind::Video;
    video.codecName = "h264";
    video.width = 320;
    video.height = 180;
    video.fpsRate = 15;
    video.fpsScale = 1;
    player::StreamInfo audio;
    audio.index = 1;
    audio.kind = player::StreamKind::Audio;
    audio.codecName = "aac";
    audio.channels = 2;
    audio.sampleRate = 48000;
    opened->streams = {video, audio};
    opened->durationNs = 40000000000LL;
    opened->directPlayBytesVerified = verified;
    return opened;
}

media::PlaybackRequest requestFor(const media::DirectPlayBinding& b) {
    media::PlaybackRequest req;
    req.source.uri = b.mediaUrl;
    req.source.available = true;
    req.source.type = media::SourceType::Http;
    req.source.versionId = b.displayLabel();
    req.source.sourceId = b.identityKey();
    req.source.directPlay = b;
    req.windowId = "wayland-window";
    return req;
}

void checkNoSecrets(const std::string& text) {
    CHECK(text.find("URL-SECRET") == std::string::npos);
    CHECK(text.find("media.example") == std::string::npos);
    CHECK(text.find("RAW-ETAG-SECRET") == std::string::npos);
    CHECK(text.find("rh_RAW_HANDLE_SECRET") == std::string::npos);
    CHECK(text.find("g_opaque") == std::string::npos);
}

} // namespace

TEST_CASE("direct-play playback: selected -> bytes verified evidence with strict private options") {
    testsupport::ScriptedMediaIo io;
    io.inventory = inventory(true);
    testsupport::VirtualClock clock;
    auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{});
    media::SessionConfig cfg;
    cfg.awaitStartDecision = true;
    media::PlayerSession session(io, std::move(pipeline), cfg);

    const media::DirectPlayBinding b = binding();
    media::PlaybackRequest req = requestFor(b);
    std::string error;
    REQUIRE(session.open(req, error));
    // Selected is intent only: no bytes verified yet, no claim.
    CHECK(session.snapshot().directPlay.active);
    CHECK(session.snapshot().directPlay.selected);
    CHECK_FALSE(session.snapshot().directPlay.bytesVerified);
    CHECK_FALSE(session.snapshot().directPlay.originalFileClaim);
    CHECK(session.snapshot().directPlay.claim.empty());

    // Production path chose openWithOptions with Strict policy + private pin.
    REQUIRE(io.openOptionCalls == 1);
    REQUIRE(io.lastOpenOptions.has_value());
    CHECK(io.lastOpenOptions->rangePolicy == player::RangeAvio::RangePolicy::Strict);
    REQUIRE(io.lastOpenOptions->grant.has_value());
    CHECK(io.lastOpenOptions->grant->mediaUrl == b.mediaUrl);
    CHECK(io.lastOpenOptions->grant->strongEtag == b.strongEtag);
    CHECK(io.lastOpenOptions->grant->byteLength == b.byteLength);
    CHECK(io.lastOpenOptions->grant->contentEncoding == "identity");
    // Default adaptive transport mode is Auto; the Single override is exposed
    // through SessionConfig/options and reaches the private reader config.
    CHECK(io.lastOpenOptions->transport.mode == player::TransportMode::Auto);
    CHECK(io.lastOpenOptions->transport.control != nullptr);

    const auto selectedJson = nlohmann::json::parse(platform::playbackEvidenceJson(
        session.snapshot(), session.route(), session.pipelineStats(),
        platform::EvidenceDiagnostics{}));
    CHECK(selectedJson["directPlay"]["stage"] == "selected");
    CHECK(selectedJson["directPlay"]["claim"].is_null());
    checkNoSecrets(selectedJson.dump());

    // Open evidence arrives: the first real range was validated against the
    // grant -> Bytes verified, still not Playing.
    session.tick(0);
    CHECK(session.snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    CHECK(session.snapshot().directPlay.bytesVerified);
    CHECK_FALSE(session.snapshot().directPlay.playing);
    CHECK_FALSE(session.snapshot().directPlay.originalFileClaim);
    const auto verifiedJson = nlohmann::json::parse(platform::playbackEvidenceJson(
        session.snapshot(), session.route(), session.pipelineStats(),
        platform::EvidenceDiagnostics{}));
    CHECK(verifiedJson["directPlay"]["stage"] == "bytesVerified");
    CHECK(verifiedJson["directPlay"]["bytesVerified"] == true);
    CHECK(verifiedJson["directPlay"]["playing"] == false);
    CHECK(verifiedJson["directPlay"]["claim"].is_null());
    CHECK(verifiedJson["directPlay"]["editionId"] == "ed_1");
    CHECK(verifiedJson["directPlay"]["representationId"] == "rep_1");
    CHECK(verifiedJson["directPlay"]["byteLength"] == 4096);
    CHECK(verifiedJson["directPlay"]["etagFingerprint"] == "0123456789abcdef");
    checkNoSecrets(verifiedJson.dump());
    std::string stopError;
    session.stop(stopError);
}

TEST_CASE("direct-play playback: Single transport override reaches strict open options") {
    testsupport::ScriptedMediaIo io;
    io.inventory = inventory(true);
    testsupport::VirtualClock clock;
    auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{});
    media::SessionConfig cfg;
    cfg.transportMode = player::TransportMode::Single;
    cfg.awaitStartDecision = true;
    media::PlayerSession session(io, std::move(pipeline), cfg);
    std::string error;
    REQUIRE(session.open(requestFor(binding()), error));
    REQUIRE(io.lastOpenOptions.has_value());
    CHECK(io.lastOpenOptions->rangePolicy == player::RangeAvio::RangePolicy::Strict);
    CHECK(io.lastOpenOptions->transport.mode == player::TransportMode::Single);
    session.tick(0);
    std::string stopError;
    session.stop(stopError);
}

TEST_CASE("direct-play playback: invalid/mismatched binding fails closed with named reasons") {
    SUBCASE("media URL mismatch before any media open") {
        testsupport::ScriptedMediaIo io;
        io.inventory = inventory(true);
        testsupport::VirtualClock clock;
        auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
            clock, testsupport::ScriptedPipelineBehavior{});
        media::PlayerSession session(io, std::move(pipeline));
        auto req = requestFor(binding());
        req.source.uri = "https://media.example/different?sig=URL-SECRET";
        std::string error;
        CHECK_FALSE(session.open(req, error));
        CHECK(error.find("STRICT_GRANT_MEDIA_URL_MISMATCH") != std::string::npos);
        CHECK(io.openOptionCalls == 0);
        CHECK(io.opens == 0);
        CHECK(session.snapshot().directPlay.claim.empty());
    }
    SUBCASE("unverified inventory bytes never publish or claim") {
        testsupport::ScriptedMediaIo io;
        io.inventory = inventory(false);
        testsupport::VirtualClock clock;
        auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
            clock, testsupport::ScriptedPipelineBehavior{});
        media::SessionConfig cfg;
        cfg.awaitStartDecision = true;
        media::PlayerSession session(io, std::move(pipeline), cfg);
        const auto b = binding();
        std::string error;
        REQUIRE(session.open(requestFor(b), error));
        session.tick(0);
        CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
        CHECK_FALSE(session.snapshot().directPlay.bytesVerified);
        CHECK_FALSE(session.snapshot().directPlay.playing);
        CHECK(session.snapshot().directPlay.claim.empty());
        const auto json = nlohmann::json::parse(platform::playbackEvidenceJson(
            session.snapshot(), session.route(), session.pipelineStats(),
            platform::EvidenceDiagnostics{}));
        CHECK(json["directPlay"]["stage"] == "failed");
        CHECK(json["directPlay"]["claim"].is_null());
        CHECK(json["directPlay"]["bytesVerified"] == false);
        CHECK(json["directPlay"]["reasonCode"] == "DIRECT_PLAY_BYTES_UNVERIFIED");
        CHECK(json["directPlay"]["failureReason"].is_string());
        checkNoSecrets(json.dump());
        std::string stopError;
        session.stop(stopError);
    }
}

TEST_CASE("direct-play evidence: only Playing permits Original file claim") {
    media::SessionSnapshot snap;
    snap.attempt = 1;
    media::DirectPlayEvidence& dp = snap.directPlay;
    dp.active = true;
    dp.selected = true;
    dp.selection = "explicit";
    dp.itemId = "12345";
    dp.editionId = "ed_1";
    dp.representationId = "rep_1";
    dp.byteLength = 4096;
    dp.etagFingerprint = "0123456789abcdef";
    dp.bytesVerified = true;
    dp.playing = false;
    dp.originalFileClaim = true; // even a stale/inconsistent bool cannot claim
    dp.claim = std::string(media::kDirectPlayOriginalFileClaim);
    auto j = nlohmann::json::parse(platform::playbackEvidenceJson(
        snap, player::RoutePlan{}, player::PipelineStats{}, platform::EvidenceDiagnostics{}));
    CHECK(j["directPlay"]["stage"] == "bytesVerified");
    CHECK(j["directPlay"]["claim"].is_null());

    dp.playing = true;
    dp.originalFileClaim = true;
    dp.claim = std::string(media::kDirectPlayOriginalFileClaim);
    j = nlohmann::json::parse(platform::playbackEvidenceJson(
        snap, player::RoutePlan{}, player::PipelineStats{}, platform::EvidenceDiagnostics{}));
    CHECK(j["directPlay"]["stage"] == "playing");
    CHECK(j["directPlay"]["playing"] == true);
    CHECK(j["directPlay"]["claim"] == "Direct Play \xE2\x80\x94 Original file");
    // Never claims DV P7 reconstruction, passthrough or zero transformation.
    const std::string text = j.dump();
    CHECK(text.find("Profile 7") == std::string::npos);
    CHECK(text.find("zero transformation") == std::string::npos);
    CHECK(text.find("reconstruct") == std::string::npos);
    // A failure always removes Playing/claim.
    dp.failureReason = "STRICT_GRANT_HTTP_412";
    dp.reasonCode = "VALIDATOR_CHANGED";
    dp.originalFileClaim = true;
    dp.claim = std::string(media::kDirectPlayOriginalFileClaim);
    j = nlohmann::json::parse(platform::playbackEvidenceJson(
        snap, player::RoutePlan{}, player::PipelineStats{}, platform::EvidenceDiagnostics{}));
    CHECK(j["directPlay"]["stage"] == "failed");
    CHECK(j["directPlay"]["reasonCode"] == "VALIDATOR_CHANGED");
}

TEST_CASE("direct-play playback: live renewal counters and typed failures reach redacted evidence") {
    testsupport::ScriptedMediaIo io;
    io.inventory = inventory(true);
    testsupport::VirtualClock clock;
    auto pipeline = std::make_unique<testsupport::ScriptedPipeline>(
        clock, testsupport::ScriptedPipelineBehavior{});
    media::SessionConfig cfg;
    cfg.awaitStartDecision = true;
    media::PlayerSession session(io, std::move(pipeline), cfg);
    const media::DirectPlayBinding b = binding();
    std::string error;
    REQUIRE(session.open(requestFor(b), error));
    REQUIRE(session.directPlayControl() != nullptr);
    session.tick(0);
    REQUIRE(session.snapshot().phase == media::SessionPhase::AwaitingStartDecision);
    player::RangeAvio::DirectPlayTransportControl::Status status;
    status.valid = true;
    status.attempt = 1;
    status.grantGeneration = 3;
    status.renewals = 2;
    status.reasonCode.clear();
    session.directPlayControl()->publishStatus(status);
    session.tick(10'000'000);
    CHECK(session.snapshot().directPlay.renewals == 2);
    CHECK(session.snapshot().directPlay.grantGeneration == 3);
    const auto liveJson = nlohmann::json::parse(platform::playbackEvidenceJson(
        session.snapshot(), session.route(), session.pipelineStats(),
        platform::EvidenceDiagnostics{}));
    CHECK(liveJson["directPlay"]["renewals"] == 2);
    CHECK(liveJson["directPlay"]["grantGeneration"] == 3);
    checkNoSecrets(liveJson.dump());

    // Start the core, then deliver a terminal identity failure: it removes
    // Playing/claim and publishes the named reason + redacted detail only.
    REQUIRE(session.continueOpen(0));
    session.tick(20'000'000);
    io.publishFailed("read failed: VALIDATOR_CHANGED: upstream "
                     "https://leak.example/?sig=URL-SECRET token=RAW-ETAG-SECRET");
    session.tick(30'000'000);
    CHECK(session.snapshot().phase == media::SessionPhase::Terminal);
    const auto failedJson = nlohmann::json::parse(platform::playbackEvidenceJson(
        session.snapshot(), session.route(), session.pipelineStats(),
        platform::EvidenceDiagnostics{}));
    CHECK(failedJson["directPlay"]["stage"] == "failed");
    CHECK(failedJson["directPlay"]["reasonCode"] == "VALIDATOR_CHANGED");
    CHECK(failedJson["directPlay"]["claim"].is_null());
    CHECK(failedJson["directPlay"]["playing"] == false);
    checkNoSecrets(failedJson.dump());
    CHECK(failedJson.dump().find("leak.example") == std::string::npos);
    std::string stopError;
    session.stop(stopError);
}
