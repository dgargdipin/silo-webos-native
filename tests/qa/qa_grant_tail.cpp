#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <httplib/httplib.h>
extern "C" {
#include <libavformat/avio.h>
}

#include "player/range_avio.hpp"

/// Pause in the credits after the reader has fetched the final window.
/// A successful Ether renewal must leave the unread ending available.
TEST_CASE("QA Ether renewal keeps the last verified window readable") {
    using namespace std::chrono;
    using Reader = player::RangeAvio;
    constexpr int window = 2 * 1024 * 1024;
    const std::string movie = std::string(window, 'A') + std::string(window, 'B');
    std::atomic<int> requests{0};
    httplib::Server server;
    server.Get("/film", [&](const auto&, auto& response) {
        ++requests;
        response.set_header("ETag", "\"original\"");
        response.set_content(movie, "video/x-matroska");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    std::jthread listener([&](std::stop_token stop) {
        std::stop_callback shutdown(stop, [&] { server.stop(); });
        server.listen_after_bind();
    });
    server.wait_until_ready();

    constexpr int64_t second = 1'000'000'000;
    std::atomic<int64_t> now{second};
    std::atomic<int> renewals{0};
    auto control = std::make_shared<Reader::DirectPlayTransportControl>();
    control->setClock([&] { return now.load(); });
    Reader::GrantExpectations grant;
    grant.itemId = "film";
    grant.editionId = "theatrical";
    grant.representationId = "original";
    grant.strongEtag = "\"original\"";
    grant.byteLength = movie.size();
    grant.attempt = 1;
    grant.grantId = "qa-old";
    grant.renewalHandle = "rh_qa_old_0123456789abcdef";
    grant.mediaUrl = "http://127.0.0.1:" + std::to_string(port) + "/film?sig=old";
    grant.remainingTtlNs = 100 * second;
    grant.control = control;
    control->setRenewalRequest([&](uint64_t attempt, uint64_t generation) {
        auto next = grant;
        next.grantGeneration = generation + 1;
        next.grantId = "qa-new";
        next.renewalHandle = "rh_qa_new_0123456789abcdef";
        next.mediaUrl = "http://127.0.0.1:" + std::to_string(port) + "/film?sig=new";
        control->submitGrantRotation(attempt, generation, next);
        ++renewals;
    });
    Reader reader;
    std::string error;
    REQUIRE_MESSAGE(reader.open(grant.mediaUrl, error, Reader::RangePolicy::Strict, &grant), error);
    REQUIRE(reader.grantVerified());
    std::vector<uint8_t> bytes(movie.size());
    constexpr int consumed = window + 64 * 1024;
    REQUIRE(avio_read(reader.context(), bytes.data(), consumed) == consumed);
    REQUIRE(bytes[consumed - 1] == 'B');
    REQUIRE(requests.load() == 2);

    now += 96 * second; // Inside the five-second lead, still authorized.
    // Deferring renewal until a later seek is also fine when no bytes are missing.
    const auto limit = steady_clock::now() + 2s;
    while (!reader.grantTerminalFailure() && !reader.grantRenewals() && steady_clock::now() < limit)
        std::this_thread::sleep_for(2ms);
    const int remaining = static_cast<int>(movie.size()) - consumed;
    const int read = avio_read(reader.context(), bytes.data() + consumed, remaining);
    CAPTURE(requests.load());
    CAPTURE(renewals.load());
    CAPTURE(reader.grantFailureReason());
    CAPTURE(read);
    CHECK_FALSE(reader.grantTerminalFailure());
    CHECK(read == remaining);
    if (read == remaining) CHECK(std::equal(bytes.begin(), bytes.end(), movie.begin()));
}
#endif
