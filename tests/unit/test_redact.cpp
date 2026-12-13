#include <doctest.h>

#include <fcntl.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "media/redact.hpp"

TEST_CASE("m3 redaction drops credentials and query values") {
    // Signed URLs: userinfo and every query value must not survive.
    const std::string signedUrl =
        "https://alice:s3cret@cdn.example.com:8443/media/movie.mkv?token=SECRETTOKEN&sig=abc123&exp=99#t=10";
    const std::string redacted = media::redactUri(signedUrl);
    CHECK(redacted.find("alice") == std::string::npos);
    CHECK(redacted.find("s3cret") == std::string::npos);
    CHECK(redacted.find("SECRETTOKEN") == std::string::npos);
    CHECK(redacted.find("abc123") == std::string::npos);
    // Scheme, host, path, parameter names and fragment stay readable.
    CHECK(redacted.find("https://cdn.example.com:8443/media/movie.mkv?") == 0);
    CHECK(redacted.find("token=***") != std::string::npos);
    CHECK(redacted.find("sig=***") != std::string::npos);
    CHECK(redacted.find("exp=***") != std::string::npos);
    CHECK(redacted.find("#t=10") != std::string::npos);
}

TEST_CASE("m3 redaction never throws and keeps credential-free URIs intact") {
    CHECK(media::redactUri("http://host/a.mkv") == "http://host/a.mkv");
    CHECK(media::redactUri("http://host/a.mkv?chapter=2") == "http://host/a.mkv?chapter=***");
    CHECK(media::redactUri("file:///media/usb/a.mkv") == "file:///media/usb/a.mkv");
    CHECK(media::redactUri("") == "");
    CHECK(media::redactUri("://") == "://");
    CHECK(media::redactUri("http://") == "http://");
    CHECK(media::redactUri("http://host/x?").find("***") == std::string::npos);
    CHECK(media::redactText("") == "");
    CHECK(media::redactText("no uri here") == "no uri here");
}

TEST_CASE("m3 redactText scrubs URIs inside log lines") {
    const std::string line =
        "open failed for http://bob:hunter2@host:8080/vod/x.mkv?token=TOPSECRET (retrying)";
    const std::string redacted = media::redactText(line);
    CHECK(redacted.find("bob") == std::string::npos);
    CHECK(redacted.find("hunter2") == std::string::npos);
    CHECK(redacted.find("TOPSECRET") == std::string::npos);
    CHECK(redacted.find("open failed for http://host:8080/vod/x.mkv?token=*** (retrying)") !=
          std::string::npos);
}

TEST_CASE("m3 a signed query after a title with parentheses stays private (F006)") {
    const std::string line =
        "open failed for https://cdn.example/Movie.(2025).mkv?sig=QA_ONLY_SIGNATURE (retrying)";
    const std::string redacted = media::redactText(line);
    CHECK(redacted.find("QA_ONLY_SIGNATURE") == std::string::npos);
    CHECK(redacted.find("https://cdn.example/Movie.(2025).mkv?sig=***") != std::string::npos);
    CHECK(redacted.find("(retrying)") != std::string::npos);
    // A URI inside prose parentheses is still redacted whole.
    const std::string paren = "retry (https://cdn.example/a.mkv?token=LEAK) now";
    const std::string parenRedacted = media::redactText(paren);
    CHECK(parenRedacted.find("LEAK") == std::string::npos);
    CHECK(parenRedacted.find("token=***") != std::string::npos);
}
