// Guards the frozen transport contract: the client and the session must share
// exactly one definition of HttpRequest/HttpResponse (Astra finding: two
// incompatible copies caused an ODR crash inside one test binary).
#include <doctest.h>

#include "ether/http_client.hpp"
#include "ether/session.hpp"

TEST_CASE("m4 ether transport contract is shared by client and session") {
    // A session transport is directly satisfiable by the client's request type.
    ether::HttpRequest request;
    request.method = "GET";
    request.url = "http://host/api/v2/system/info";
    request.identity.bearerToken = "t";
    CHECK(request.extraHeaders.empty());

    ether::HttpResponse response;
    response.error = ether::HttpError::Ok;
    CHECK(response.ok());

    // The injected transport signature is the client's own types.
    ether::Transport transport = [](const ether::HttpRequest&) {
        ether::HttpResponse ok;
        ok.status = 200;
        ok.body = "{}";
        return ok;
    };
    ether::EtherSettings settings;
    settings.baseUrl = "http://host";
    ether::EtherSession session(transport, settings);
    CHECK(session.status().state == ether::SessionState::Configured);
}
