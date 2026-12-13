#include <doctest.h>

#ifdef SILO_HAVE_LIBCURL
#include <string>
#include <thread>

#include <httplib/httplib.h>

#include "ether/http_client.hpp"

/// A viewer backs out of an Ether movie. Even without a final position sample,
/// DELETE must carry both IDs for Ether to acknowledge the stop (API §7).
TEST_CASE("QA Ether stop delivers the installation and stop IDs over HTTP") {
    httplib::Server server;
    const std::string path = "/api/v2/playback/qa-session";
    const std::string body = R"({"installation_id":"qa-tv","stop_id":"qa-stop"})";
    std::string received;
    server.Delete(path, [&](const httplib::Request& req, httplib::Response& res) {
        received = req.body;
        res.status = received.empty() ? 400 : 200;
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    REQUIRE(port > 0);
    ether::HttpRequest request;
    request.url = "http://127.0.0.1:" + std::to_string(port) + path;
    request.method = "DELETE";
    request.identity.deviceId = "qa-device";
    request.identity.bearerToken = "qa-viewer";
    request.body = body;

    std::thread listener([&] { server.listen_after_bind(); });
    server.wait_until_ready();
    const auto response = ether::perform(request);
    server.stop();
    listener.join();

    CAPTURE(response.status);
    CAPTURE(request.body.size());
    CAPTURE(received.size());
    CHECK(received == body);
    CHECK(response.ok());
}
#endif
