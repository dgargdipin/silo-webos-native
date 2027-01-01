#include "doctest.h"

#include <chrono>
#include <thread>

#include "ether/auth_flow.hpp"
#include "ether/session.hpp"
#include "ui/qr_code.hpp"

namespace {

ether::AuthEvent waitAuthEvent(ether::AuthFlowService& svc) {
    for (int i = 0; i < 200; ++i) {
        if (auto ev = svc.poll()) return *ev;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    FAIL("timed out waiting for AuthEvent");
    return {};
}

} // namespace

TEST_CASE("qr_code encodes pairing URLs into valid finder-patterned matrices and RGB images") {
    const auto qr = ui::encodeQrCode("http://192.168.1.5:32400/ether/me?code=UA9UFX");
    REQUIRE(qr.has_value());
    CHECK(qr->size >= 29);
    // Top-left 7x7 finder outer border is dark; inner 5x5 ring is light; center 3x3 is dark.
    CHECK(qr->get(0, 0));
    CHECK(qr->get(6, 0));
    CHECK(qr->get(0, 6));
    CHECK_FALSE(qr->get(1, 1));
    CHECK(qr->get(3, 3));
    // Dark module at (8, size - 8)
    CHECK(qr->get(8, qr->size - 8));

    const auto img = ui::renderQrImage(*qr, 296);
    REQUIRE(img != nullptr);
    CHECK(img->width > 200);
    CHECK(img->height == img->width);
    CHECK(img->rgb.size() == static_cast<std::size_t>(img->width) * img->height * 3u);
    // Quiet zone top-left pixel is pure white
    CHECK(img->rgb[0] == 255);
    CHECK(img->rgb[1] == 255);
    CHECK(img->rgb[2] == 255);
}

TEST_CASE("ether session refreshes expired access token automatically on 401") {
    int calls = 0;
    bool refreshedCallbackFired = false;
    ether::EtherSettings saved;
    ether::Transport fake = [&](const ether::HttpRequest& req) {
        ++calls;
        ether::HttpResponse r;
        r.error = ether::HttpError::Ok;
        if (req.url.ends_with("/api/v2/auth/refresh")) {
            r.status = 200;
            r.body = R"({"access_token":"new-tok","refresh_token":"new-ref","expires_in":3600})";
            return r;
        }
        if (req.identity.bearerToken == "old-tok") {
            r.status = 401;
            r.body = "Unauthorized";
            return r;
        }
        CHECK(req.identity.bearerToken == "new-tok");
        r.status = 200;
        r.body = R"({"ok":true})";
        return r;
    };
    ether::EtherSettings s;
    s.baseUrl = "http://ether.local:32400";
    s.token = "old-tok";
    s.refreshToken = "old-ref";
    ether::EtherSession session(fake, s);
    session.setTokenRefreshHandler([&](const ether::EtherSettings& updated) {
        refreshedCallbackFired = true;
        saved = updated;
    });

    const ether::HttpResponse resp = session.getJson("/api/v2/home");
    CHECK(resp.status == 200);
    CHECK(calls == 3);
    CHECK(refreshedCallbackFired);
    CHECK(saved.token == "new-tok");
    CHECK(saved.refreshToken == "new-ref");
    CHECK(session.redacted("err new-tok and new-ref") == "err *** and ***");
}

TEST_CASE("auth_flow handles QR start, poll approval, and password login off-frame") {
    ether::Transport fake = [](const ether::HttpRequest& req) {
        ether::HttpResponse r;
        r.error = ether::HttpError::Ok;
        if (req.url.ends_with("/api/v2/auth/device/start")) {
            r.status = 201;
            r.body = R"({
                "device_code":"dev-secret-1",
                "user_code":"UA9UFX",
                "verification_uri":"http://ether.local/ether/me",
                "verification_uri_complete":"http://ether.local/ether/me?code=UA9UFX",
                "expires_in":599,
                "interval":5
            })";
            return r;
        }
        if (req.url.ends_with("/api/v2/auth/device/poll")) {
            r.status = 200;
            r.body = R"({
                "status":"approved",
                "poll_after":5,
                "tokens":{
                    "access_token":"qr-access",
                    "refresh_token":"qr-refresh",
                    "user":{"id":"u1","username":"dipin"}
                }
            })";
            return r;
        }
        if (req.url.ends_with("/api/v2/auth/login")) {
            r.status = 200;
            r.body = R"({
                "access_token":"pw-access",
                "refresh_token":"pw-refresh",
                "user":{"id":"u1","username":"dipin"}
            })";
            return r;
        }
        r.status = 404;
        return r;
    };

    ether::AuthFlowService svc(fake);
    ether::EtherSettings s;
    s.baseUrl = "http://ether.local:32400";

    const auto startId = svc.requestDeviceStart(s);
    const auto started = waitAuthEvent(svc);
    CHECK(started.requestId == startId);
    CHECK(started.kind == ether::AuthEvent::Kind::DeviceStarted);
    CHECK(started.device.userCode == "UA9UFX");

    const auto pollId = svc.requestDevicePoll(s, started.device.deviceCode);
    const auto approved = waitAuthEvent(svc);
    CHECK(approved.requestId == pollId);
    CHECK(approved.kind == ether::AuthEvent::Kind::DeviceApproved);
    CHECK(approved.tokens.accessToken == "qr-access");
    CHECK(approved.tokens.refreshToken == "qr-refresh");
    CHECK(approved.tokens.username == "dipin");

    const auto pwId = svc.requestPasswordLogin(s, "dipin", "secret");
    const auto loggedIn = waitAuthEvent(svc);
    CHECK(loggedIn.requestId == pwId);
    CHECK(loggedIn.kind == ether::AuthEvent::Kind::PasswordSucceeded);
    CHECK(loggedIn.tokens.accessToken == "pw-access");
}
