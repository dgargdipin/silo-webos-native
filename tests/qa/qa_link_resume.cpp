#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include <httplib/httplib.h>
extern "C" {
#include <libavutil/intreadwrite.h>
}

#include "media/library_store.hpp"
#include "media/redact.hpp"
#include "player/demuxer.hpp"

namespace {
// Equal-length responses without changing the audiovisual streams. Append
// one EBML Void element to the end of each fixture's Matroska Segment.
std::string paddedMovie(const char* path) {
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    std::string bytes(std::istreambuf_iterator<char>{file}, {});
    constexpr size_t length = 5 * 1024 * 1024;
    const auto segment = bytes.find("\x18\x53\x80\x67");
    REQUIRE(segment != std::string::npos);
    const auto start = segment + 12; // ID and eight-byte size field
    REQUIRE(start < bytes.size());
    const uint64_t marker = 1ULL << 56;
    REQUIRE(AV_RB64(bytes.data() + segment + 4) == marker + bytes.size() - start);
    const auto end = bytes.size();
    REQUIRE(end + 5 < length);
    bytes.resize(length);
    AV_WB64(bytes.data() + segment + 4, marker + length - start);
    bytes[end] = static_cast<char>(0xec);
    AV_WB32(bytes.data() + end + 1, 0x10000000u + length - end - 5);
    return bytes;
}
} // namespace

/// Stop one episode at 30 seconds, then open a different signed link on
/// the same object store. The server selects each movie by its object key.
TEST_CASE("QA a different object key cannot inherit another movie's resume point") {
    const auto first = paddedMovie(SILO_FIXTURE_DIR "/dual-audio.mkv");
    const auto second = paddedMovie(SILO_FIXTURE_DIR "/long-mixed.mkv");
    httplib::Server server;
    server.Get("/download", [&](const httplib::Request& req, httplib::Response& res) {
        const auto key = req.get_param_value("key");
        if (key == "ep1.mkv") {
            res.set_content(first, "video/x-matroska");
            res.set_header("ETag", "\"QA_EP1\"");
        } else if (key == "ep2.mkv") {
            res.set_content(second, "video/x-matroska");
            res.set_header("ETag", "\"QA_EP2\"");
        } else {
            res.status = 404;
        }
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::thread listener([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    const auto base = "http://127.0.0.1:" + std::to_string(port) + "/download?key=";
    const auto a = base + "ep1.mkv&sig=QA_ONE";
    const auto b = base + "ep2.mkv&sig=QA_TWO";
    player::Demuxer one, two;
    std::string errorA, errorB;
    const bool openedA = one.openUrl(a, errorA);
    const bool openedB = two.openUrl(b, errorB);
    server.stop();
    listener.join();
    REQUIRE_MESSAGE(openedA, errorA);
    REQUIRE_MESSAGE(openedB, errorB);
    constexpr int64_t position = 30'000'000'000;
    REQUIRE(one.durationNs() > position);
    REQUIRE(two.durationNs() > one.durationNs());

    const auto idA = media::mediaIdentity(a, one.resourceIdentity());
    const auto idB = media::mediaIdentity(b, two.resourceIdentity());
    // Only a strong validator proves a durable identity for a network locator;
    // without one this scenario could not exist at all.
    REQUIRE_MESSAGE(!idA.empty(), "the first object proved no identity");
    REQUIRE_MESSAGE(!idB.empty(), "the second object proved no identity");
    CHECK(idA != idB);
    media::LibraryStore library;
    library.recordProgress(idA, "Episode 1", media::redactUri(a),
                           media::IdentityStrength::Verified, position, one.durationNs(), 1);
    const auto resume = library.checkpoint(idB);
    CAPTURE(one.durationNs());
    CAPTURE(two.durationNs());
    CAPTURE(idA == idB);
    CAPTURE(resume ? resume->positionNs : -1);
    CHECK_FALSE(resume.has_value());
}
#endif
