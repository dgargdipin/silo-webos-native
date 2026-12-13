#include <doctest.h>

#include <algorithm>
#include <nlohmann/json.hpp>

#include "player/artifact_hash.hpp"
#include "player/load_payload.hpp"

TEST_CASE("artifact hash: SHA-256 known vectors") {
    // FIPS 180-4 / NIST examples: empty, "abc", the two-block message and a
    // streamed million-byte input that crosses many block boundaries.
    CHECK(player::sha256Hex("", 0) ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(player::sha256Hex("abc", 3) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const std::string twoBlocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(player::sha256Hex(twoBlocks.data(), twoBlocks.size()) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    const std::string million(1000000, 'a');
    player::Sha256 streamed;
    for (size_t off = 0; off < million.size(); off += 7777)
        streamed.update(million.data() + off, std::min<size_t>(7777, million.size() - off));
    CHECK(player::Sha256::hex(streamed.finish()) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("artifact identity: match, mismatch and unavailable snapshots") {
    using player::ArtifactIdentity;
    const std::string observed(64, 'a');
    const std::string staged(64, 'a');
    const std::string other(64, 'b');
    // The snapshot publishes true/false/null for these three cases.
    CHECK(player::compareArtifactIdentity(observed, staged) == ArtifactIdentity::Match);
    CHECK(player::compareArtifactIdentity(observed, other) == ArtifactIdentity::Mismatch);
    // Unavailable is not a match: a missing side stays null.
    CHECK(player::compareArtifactIdentity("", staged) == ArtifactIdentity::Unavailable);
    CHECK(player::compareArtifactIdentity(observed, "") == ArtifactIdentity::Unavailable);
    CHECK(player::compareArtifactIdentity("", "") == ArtifactIdentity::Unavailable);
}

TEST_CASE("run identity json: staged/match fields for both artifacts, nulls when unavailable") {
    // Every artifact publishes the same three fields. Unavailable is JSON
    // null (never false, never a substituted empty string).
    player::RunIdentity none;
    auto j = nlohmann::json::parse(player::runIdentityJson(none));
    CHECK(j["id"].is_null());
    for (const char* name : {"binarySha256", "fixtureSha256"}) {
        CAPTURE(name);
        CHECK(j[std::string(name)].is_null());
        CHECK(j[std::string(name) + "Staged"].is_null());
        CHECK(j[std::string(name) + "Match"].is_null());
    }

    player::RunIdentity both;
    both.runId = "run-1";
    both.binarySha256 = std::string(64, 'a');
    both.binaryStagedSha256 = std::string(64, 'a');
    both.fixtureSha256 = std::string(64, 'b');
    both.fixtureStagedSha256 = std::string(64, 'c');
    j = nlohmann::json::parse(player::runIdentityJson(both));
    CHECK(j["id"] == "run-1");
    CHECK(j["binarySha256"] == std::string(64, 'a'));
    CHECK(j["binarySha256Staged"] == std::string(64, 'a'));
    CHECK(j["binarySha256Match"] == true);
    CHECK(j["fixtureSha256"] == std::string(64, 'b'));
    CHECK(j["fixtureSha256Staged"] == std::string(64, 'c'));
    CHECK(j["fixtureSha256Match"] == false);

    // One side unavailable: that artifact's match is null, the other keeps
    // its independent verdict.
    both.fixtureStagedSha256.clear();
    j = nlohmann::json::parse(player::runIdentityJson(both));
    CHECK(j["fixtureSha256Staged"].is_null());
    CHECK(j["fixtureSha256Match"].is_null());
    CHECK(j["binarySha256Match"] == true);
}

TEST_CASE("run identity descriptor: staged fields are validated, never guessed") {
    player::RunIdentity id;
    CHECK_FALSE(player::parseRunIdentity("not json", id));
    CHECK_FALSE(player::parseRunIdentity("[]", id));

    const std::string upper(64, 'A');
    CHECK(player::parseRunIdentity(
        std::string(R"({"runId":"run-9","binarySha256":")") + upper +
            R"(","fixtureSha256":null})",
        id));
    CHECK(id.runId == "run-9");
    CHECK(id.binaryStagedSha256 == std::string(64, 'a')); // normalized like the runner
    CHECK(id.fixtureStagedSha256.empty());                // null is unavailable

    // A malformed or non-string hash is unavailable, not trusted.
    CHECK(player::parseRunIdentity(R"({"binarySha256":"abc"})", id));
    CHECK(id.binaryStagedSha256.empty());
    CHECK(player::parseRunIdentity(R"({"fixtureSha256":42})", id));
    CHECK(id.fixtureStagedSha256.empty());
    CHECK(player::parseRunIdentity(R"({"fixtureSha256":")" + std::string(63, 'f') + "z\"}", id));
    CHECK(id.fixtureStagedSha256.empty());
}

TEST_CASE("load payload: Kodi BUFFERSTREAM shape") {
    player::LoadSpec spec;
    spec.windowId = "win-1";
    spec.videoCodec = "H264";
    spec.audioCodec = "AAC";
    spec.needAudio = true;
    spec.width = 320;
    spec.height = 180;
    spec.fpsRate = 15;
    spec.fpsScale = 1;
    const std::string out = player::buildLoadPayload(spec);
    const auto wrapped = nlohmann::json::parse(out);
    REQUIRE(wrapped.contains("args"));
    REQUIRE(wrapped["args"].is_array());
    const auto& j = wrapped["args"][0];
    CHECK(j["mediaTransportType"] == "BUFFERSTREAM");
    CHECK(j["option"]["windowId"] == "win-1");
    CHECK(j["option"]["needAudio"] == true);
    const auto& contents = j["option"]["externalStreamingInfo"]["contents"];
    CHECK(contents["format"] == "RAW");
    CHECK(contents["provider"] == "dev.ether.silowebos.native");
    CHECK(contents["codec"]["video"] == "H264");
    CHECK(contents["codec"]["audio"] == "AAC");
    CHECK(contents["esInfo"]["seperatedPTS"] == true);
    CHECK(contents["esInfo"]["videoWidth"] == 320);
    CHECK(contents["esInfo"]["videoHeight"] == 180);
    CHECK(contents["esInfo"]["videoFpsValue"] == 15);
}

TEST_CASE("feed payload: esData/pts/size from packet") {
    player::Packet p;
    p.kind = player::StreamKind::Video;
    p.hasPts = true;
    p.ptsNs = 123456789;
    p.data = std::make_shared<const std::string>("0123456789");
    const auto j = nlohmann::json::parse(player::buildFeedPayload(p));
    CHECK(j["esData"] == 1);
    CHECK(j["pts"] == 123456789);
    CHECK(j["bufferSize"] == 10);
    CHECK(j["bufferAddr"].get<std::string>().rfind("0x", 0) == 0);

    p.kind = player::StreamKind::Audio;
    const auto ja = nlohmann::json::parse(player::buildFeedPayload(p));
    CHECK(ja["esData"] == 2);
}

TEST_CASE("setTimeToDecode payload + codec names") {
    const auto j = nlohmann::json::parse(player::buildSetTimeToDecodePayload(42));
    CHECK(j["position"] == 42);
    CHECK(player::pipelineCodecName("h264") == "H264");
    CHECK(player::pipelineCodecName("hevc") == "H265");
    CHECK(player::pipelineCodecName("eac3") == "AC3 PLUS");
    CHECK(player::pipelineCodecName("dts") == "DTS");
    CHECK(player::pipelineCodecName("wmv3").empty());
}

// Adapted from Kodi TestStreamUtils (GPL-2.0-or-later,
// xbmc/utils/test/TestStreamUtils.cpp @ eb23114): same assertions,
// gtest -> doctest, StreamUtils::GetCodecPriority -> audioCodecPriority.
TEST_CASE("audio codec priority: Kodi StreamUtils table") {
    CHECK(player::audioCodecPriority("") == 0);
    CHECK(player::audioCodecPriority("ac3") == 1);
    CHECK(player::audioCodecPriority("dts") == 2);
    CHECK(player::audioCodecPriority("eac3") == 3);
    CHECK(player::audioCodecPriority("eac3_ddp_atmos") == 4);
    CHECK(player::audioCodecPriority("dtshd_hra") == 5);
    CHECK(player::audioCodecPriority("dtshd_ma") == 6);
    CHECK(player::audioCodecPriority("truehd") == 7);
    CHECK(player::audioCodecPriority("flac") == 8);
    CHECK(player::audioCodecPriority("dtshd_ma_x") == 9);
    CHECK(player::audioCodecPriority("dtshd_ma_x_imax") == 10);
    CHECK(player::audioCodecPriority("truehd_atmos") == 11);
    CHECK(player::audioCodecPriority("aac") == 0); // not in Kodi table
    CHECK(player::audioCodecPriority("opus") == 0);
}

TEST_CASE("load payload: DolbyHdrInfo + pipeline names VP9/AV1") {
    player::LoadSpec spec;
    spec.videoCodec = "H265";
    spec.dolbyProfile = 8;
    const auto j = nlohmann::json::parse(player::buildLoadPayload(spec));
    const auto& c = j["args"][0]["option"]["externalStreamingInfo"]["contents"];
    CHECK(c["DolbyHdrInfo"]["profileId"] == 8);
    CHECK(c["DolbyHdrInfo"]["trackType"] == "single");
    CHECK(c["DolbyHdrInfo"]["encryptionType"] == "clear");
    CHECK(player::pipelineCodecName("vp9") == "VP9");
    CHECK(player::pipelineCodecName("av1") == "AV1");
}

TEST_CASE("load payload: Kodi buffering/streamQuality/adaptive blocks") {
    // Kodi MediaPipelineWebOS.cpp @ eb23114 :683-716, constants :78-85.
    player::LoadSpec spec;
    spec.videoCodec = "VP9";
    spec.maxWidth = 3840;
    spec.maxHeight = 2160;
    spec.maxFrameRate = 60;
    const auto j = nlohmann::json::parse(player::buildLoadPayload(spec));
    const auto& opt = j["args"][0]["option"];
    const auto& esi = opt["externalStreamingInfo"];
    CHECK(esi["streamQualityInfo"] == true);
    CHECK(esi["streamQualityInfoNonFlushable"] == true);
    CHECK(esi["streamQualityInfoCorruptedFrame"] == true);
    const auto& bc = esi["bufferingCtrInfo"];
    CHECK(bc["preBufferByte"] == 0);
    CHECK(bc["srcBufferLevelVideo"]["minimum"] == 1048576);
    CHECK(bc["srcBufferLevelVideo"]["maximum"] == 8388608);
    CHECK(bc["srcBufferLevelAudio"]["maximum"] == 2097152);
    CHECK(opt["adaptiveStreaming"]["adaptiveResolution"] == true);
    CHECK(opt["adaptiveStreaming"]["maxWidth"] == 3840);
    CHECK(opt["adaptiveStreaming"]["maxHeight"] == 2160);
    CHECK(opt["adaptiveStreaming"]["maxFrameRate"] == 60);
    // No caps queried => no adaptive block (Kodi logs error, continues).
    player::LoadSpec bare;
    bare.videoCodec = "H264";
    const auto j2 = nlohmann::json::parse(player::buildLoadPayload(bare));
    CHECK(j2["args"][0]["option"].contains("adaptiveStreaming") == false);
}

TEST_CASE("load payload: DolbyHdrInfo dual-layer and AV1 profile 10") {
    // trackType must describe the layers being fed (Kodi :622-626).
    player::LoadSpec dual;
    dual.videoCodec = "H265";
    dual.dolbyProfile = 7;
    dual.dolbyDualTrack = true;
    // Re-fetch the node after every parse: a reference into `j` dangles
    // once `j` is reassigned (this exact bug was a real ASan finding).
    auto doviOf = [](const player::LoadSpec& spec) {
        const auto j = nlohmann::json::parse(player::buildLoadPayload(spec));
        return j["args"][0]["option"]["externalStreamingInfo"]["contents"]["DolbyHdrInfo"];
    };
    auto c = doviOf(dual);
    CHECK(c["profileId"] == 7);
    CHECK(c["trackType"] == "dual");
    CHECK(c["encryptionType"] == "clear");

    player::LoadSpec av1;
    av1.videoCodec = "AV1";
    av1.dolbyProfile = 10;
    c = doviOf(av1);
    CHECK(c["profileId"] == 10);
    CHECK(c["trackType"] == "single");
    // No DV record => no DolbyHdrInfo node at all (plain HDR10/HLG path).
    player::LoadSpec plain;
    plain.videoCodec = "H265";
    const auto j = nlohmann::json::parse(player::buildLoadPayload(plain));
    CHECK(!j["args"][0]["option"]["externalStreamingInfo"]["contents"].contains("DolbyHdrInfo"));
}

TEST_CASE("load payload: codec-specific audio options merge into contents") {
    // Kodi SetupAudio passes optInfo = contents, so dtsInfo etc. sit
    // beside esInfo (MediaPipelineWebOS.cpp :850-947 @ eb23114).
    player::LoadSpec spec;
    spec.videoCodec = "H265";
    spec.audioCodec = "DTS";
    spec.needAudio = true;
    spec.audioOptJson = R"({"dtsInfo":{"channels":6,"frequency":48}})";
    const auto j = nlohmann::json::parse(player::buildLoadPayload(spec));
    const auto& c = j["args"][0]["option"]["externalStreamingInfo"]["contents"];
    CHECK(c["dtsInfo"]["channels"] == 6);
    CHECK(c["dtsInfo"]["frequency"] == 48);
    CHECK(c["codec"]["audio"] == "DTS");
    // Malformed options are ignored, never crash or corrupt the payload.
    player::LoadSpec bad = spec;
    bad.audioOptJson = "{not json";
    const auto j2 = nlohmann::json::parse(player::buildLoadPayload(bad));
    CHECK(!j2["args"][0]["option"]["externalStreamingInfo"]["contents"].contains("dtsInfo"));
}

TEST_CASE("audio route: one descriptor for load, attach, switch, software output") {
    const player::AudioRoute passthrough =
        player::makeAudioRoute(3, "aac", R"({"aacInfo":{"channels":2}})");
    CHECK(passthrough.streamIndex == 3);
    CHECK(passthrough.sourceCodec == "aac");
    CHECK(passthrough.wireCodec == "AAC");
    CHECK_FALSE(passthrough.softwareOutput);
    CHECK(passthrough.attached());
    CHECK(passthrough.optInfoJson == R"({"aacInfo":{"channels":2}})");
    CHECK(player::audioRouteError(passthrough).empty());

    // Software output records the source and the wire codec separately.
    const player::AudioRoute software = player::makeAudioRoute(1, "dts", "", "AC3");
    CHECK(software.sourceCodec == "dts");
    CHECK(software.wireCodec == "AC3");
    CHECK(software.softwareOutput);

    // No audio at all is a valid (unattached) route.
    const player::AudioRoute none;
    CHECK(player::audioRouteError(none).empty());
    CHECK_FALSE(none.attached());
}

TEST_CASE("audio route: unsupported combinations are rejected") {
    // Output declared without a source stream.
    CHECK_FALSE(player::audioRouteError(player::makeAudioRoute(-1, "", "", "AC3")).empty());
    // Codec the pipeline has no name for.
    CHECK_FALSE(player::audioRouteError(player::makeAudioRoute(1, "wmv3")).empty());
    // Software output is AC3-only (AudioTranscoder target).
    CHECK_FALSE(player::audioRouteError(player::makeAudioRoute(1, "dts", "", "AAC")).empty());
    // Passthrough wire codec must match the source codec.
    player::AudioRoute mismatch = player::makeAudioRoute(1, "aac");
    mismatch.wireCodec = "AC3";
    CHECK_FALSE(player::audioRouteError(mismatch).empty());
    // Kodi DTS profile variants are valid only for a DTS source.
    player::AudioRoute dtsx = player::makeAudioRoute(1, "dts");
    dtsx.wireCodec = "DTSX";
    CHECK(player::audioRouteError(dtsx).empty());
    dtsx.sourceCodec = "aac";
    CHECK_FALSE(player::audioRouteError(dtsx).empty());
    // A pending (not yet attached) route is allowed for a known codec.
    player::AudioRoute pending = player::makeAudioRoute(1, "aac");
    pending.wireCodec.clear();
    CHECK(player::audioRouteError(pending).empty());
}

TEST_CASE("audio route: every fed packet must belong to the active route") {
    using player::StreamKind;
    const player::AudioRoute route = player::makeAudioRoute(7, "aac");
    player::Packet p;
    p.kind = StreamKind::Audio;
    p.streamIndex = 7;
    CHECK(player::packetBelongsToAudioRoute(route, p));
    p.streamIndex = 8; // the other audio track of a mixed file
    CHECK_FALSE(player::packetBelongsToAudioRoute(route, p));
    p.streamIndex = 7;
    p.kind = StreamKind::Video;
    CHECK_FALSE(player::packetBelongsToAudioRoute(route, p));
    // No attached route => no audio packet is feedable.
    player::AudioRoute pending = route;
    pending.wireCodec.clear();
    p.kind = StreamKind::Audio;
    CHECK_FALSE(player::packetBelongsToAudioRoute(pending, p));
}

TEST_CASE("audio options: built from the effective wire codec") {
    // Kodi SetupAudio options describe what the pipeline decodes, not what
    // the file carries: software AC3 output must not retain AAC/DTS options.
    auto parse = [](const std::string& s) { return nlohmann::json::parse(s); };
    auto j = parse(player::audioOptInfoJson("AC3", 6, 48000, 20, true));
    CHECK(j.contains("ac3PlusInfo"));
    CHECK_FALSE(j.contains("aacInfo"));
    CHECK_FALSE(j.contains("dtsInfo"));
    CHECK(j["ac3PlusInfo"]["channels"] == 6);
    j = parse(player::audioOptInfoJson("AC3 PLUS", 6, 48000, 0, true));
    CHECK(j.contains("ac3PlusInfo"));
    // DTS profile variants keep dtsInfo.
    for (const char* wire : {"DTS", "DTSX", "DTSE"}) {
        CAPTURE(wire);
        j = parse(player::audioOptInfoJson(wire, 6, 48000, 0, true));
        CHECK(j.contains("dtsInfo"));
        CHECK_FALSE(j.contains("ac3PlusInfo"));
    }
    // AAC: Kodi sends profile+1, raw framing only with extradata.
    j = parse(player::audioOptInfoJson("AAC", 2, 44100, 1, true));
    CHECK(j["aacInfo"]["profile"] == 2);
    CHECK(j["aacInfo"]["format"] == "raw");
    CHECK(j["aacInfo"]["frequency"].get<double>() == doctest::Approx(44.1));
    j = parse(player::audioOptInfoJson("AAC", 2, 44100, 1, false));
    CHECK(j["aacInfo"]["format"] == "adts");
    // Wire codecs without Kodi-specific options carry none.
    CHECK(player::audioOptInfoJson("", 2, 48000, 0, true).empty());
    CHECK(player::audioOptInfoJson("MP3", 2, 48000, 0, true).empty());
}

// Scheduler coverage lives here because this is the only test file this
// change owns; the cases exercise src/player/packet_queue.{hpp,cpp}.
namespace {
player::Packet schedPacket(player::StreamKind kind, int64_t ptsNs, int64_t durationNs, uint64_t seq) {
    player::Packet p;
    p.kind = kind;
    p.streamIndex = kind == player::StreamKind::Video ? 0 : 1;
    p.hasPts = true;
    p.ptsNs = ptsNs;
    p.dtsNs = ptsNs;
    p.durationNs = durationNs;
    p.data = std::make_shared<const std::string>("x");
    p.seq = seq;
    return p;
}

player::FeedOutcome acceptFeed(player::FeedChoice, const player::Packet&) {
    player::FeedOutcome out;
    out.elapsedNs = 1000;
    out.attempt = player::FeedAttempt::Accepted;
    return out;
}
} // namespace

TEST_CASE("feed scheduler: backward seek invalidates the stale presentation sample") {
    player::PacketQueue videoQ(player::QueueLimits{1000, 1u << 20}), audioQ;
    player::FeedScheduler sched;
    const int64_t second = 1000LL * 1000 * 1000;
    sched.onPresentation(10 * second);
    for (uint64_t i = 1; i <= 5; ++i)
        REQUIRE(videoQ.push(schedPacket(player::StreamKind::Video, 10 * second + (int64_t)i * 40000000,
                                        40000000, i)) == player::PushResult::Ok);
    sched.pump(10 * second, videoQ, audioQ, acceptFeed);
    REQUIRE(sched.hasAccepted(player::StreamKind::Video));

    // Backward seek to 1 s: the pre-seek 10 s sample is stale and must not
    // keep the new segment permanently "starved" (negative lead).
    videoQ.clear();
    sched.onSeek();
    for (uint64_t i = 0; i < 300; ++i)
        REQUIRE(videoQ.push(schedPacket(player::StreamKind::Video, second + (int64_t)i * 10000000,
                                        10000000, 100 + i)) == player::PushResult::Ok);
    for (int wake = 0; wake < 100; ++wake) sched.pump(2 * second, videoQ, audioQ, acceptFeed);
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) <= second + 1600000000LL + 10000000LL);
    CHECK_FALSE(videoQ.empty()); // horizon-retained, not dropped
}

TEST_CASE("feed scheduler: preroll escape unblocks a zero-frame stream") {
    // A pipeline that never reports presentation cannot advance the clock,
    // so the 1.6 s horizon alone would stop feeding before drain forever.
    player::PacketQueue videoQ(player::QueueLimits{1000, 1u << 20}), audioQ;
    player::FeedScheduler sched;
    for (uint64_t i = 0; i < 300; ++i)
        REQUIRE(videoQ.push(schedPacket(player::StreamKind::Video, (int64_t)i * 10000000,
                                        10000000, i + 1)) == player::PushResult::Ok);
    for (int wake = 0; wake < 100; ++wake) sched.pump(0, videoQ, audioQ, acceptFeed);
    const int64_t boundedNs = sched.acceptedEndNs(player::StreamKind::Video);
    CHECK(boundedNs <= 1600000000LL + 10000000LL);
    CHECK_FALSE(videoQ.empty());

    sched.setPrerollEscape(true);
    CHECK(sched.nextWakeDelayNs(0, videoQ, audioQ) == 0);
    for (int wake = 0; wake < 100; ++wake) sched.pump(0, videoQ, audioQ, acceptFeed);
    CHECK(sched.acceptedEndNs(player::StreamKind::Video) > boundedNs);
    CHECK(videoQ.empty());
}

TEST_CASE("feed scheduler: stream reset reprimes a switched audio track") {
    player::PacketQueue videoQ, audioQ;
    player::FeedScheduler sched;
    const int64_t second = 1000LL * 1000 * 1000;
    sched.onPresentation(2 * second);
    REQUIRE(audioQ.push(schedPacket(player::StreamKind::Audio, 0, 0, 1)) ==
            player::PushResult::Ok);
    sched.pump(2 * second, videoQ, audioQ, acceptFeed);
    REQUIRE(audioQ.push(schedPacket(player::StreamKind::Audio, 10 * second, 0, 2)) ==
            player::PushResult::Ok);
    sched.pump(2 * second, videoQ, audioQ, acceptFeed);
    REQUIRE(sched.hasAccepted(player::StreamKind::Audio));
    // The old track's 10 s accepted end blocks the new track at 2 s.
    REQUIRE(audioQ.push(schedPacket(player::StreamKind::Audio, 2 * second, 0, 3)) ==
            player::PushResult::Ok);
    CHECK(sched.choose(2 * second, videoQ, audioQ) == player::FeedChoice::None);
    sched.onStreamReset(player::StreamKind::Audio); // switch: reprime the new track
    CHECK(sched.choose(2 * second, videoQ, audioQ) == player::FeedChoice::Audio);
}
