#include <doctest.h>

#include <nlohmann/json.hpp>

#include "player/load_payload.hpp"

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
