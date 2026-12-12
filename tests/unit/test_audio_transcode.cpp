#include <doctest.h>
#include "player/audio_transcode.hpp"
#include "player/demuxer.hpp"
#include <string>

#ifdef SILO_HAVE_SWRESAMPLE
TEST_CASE("audio transcode: DTS fixture packet chain -> AC3 frames") {
    player::Demuxer d;
    std::string err;
    REQUIRE(d.open(std::string(SILO_FIXTURE_DIR) + "/spike-dts.mkv", err));
    const auto* a = d.findStream(player::StreamKind::Audio);
    REQUIRE(a != nullptr);
    player::AudioTranscoder tc;
    REQUIRE(tc.open(a->codecName, a->sampleRate, a->channels));
    size_t inPackets = 0, outPackets = 0, outBytes = 0;
    player::Packet pkt;
    while (d.readNext(pkt)) {
        if (pkt.kind != player::StreamKind::Audio) continue;
        std::vector<player::Packet> out;
        REQUIRE(tc.transcode(pkt, out));
        for (const auto& o : out) { ++outPackets; outBytes += o.size(); CHECK(o.size() > 0); }
        if (++inPackets >= 20) break;
    }
    CHECK(inPackets > 0);
    CHECK(outPackets > 0);
    CHECK(outBytes > 0);
}
#endif
