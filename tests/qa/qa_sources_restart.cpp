#include <doctest.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "platform/shell_runtime.hpp"

/// Save two episodes, paste the second link again with an uppercase scheme,
/// then restart the app. A duplicate must not invalidate the entire list.
TEST_CASE("QA repasting a link with HTTPS in capitals keeps Sources readable after restart") {
    char name[] = "tests/qa/.sources-XXXXXX";
    REQUIRE(::mkdtemp(name) != nullptr);
    struct Scratch {
        std::filesystem::path dir;
        ~Scratch() {
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        }
    } scratch{name};
    const auto path = (scratch.dir / "sources.json").string();
    const std::string first = "https://cdn.test/E01.mkv?sig=QaOne";
    const std::string second = "https://cdn.test/E02.mkv?sig=QaTwo";
    platform::ShellRuntime shell({}, path);
    REQUIRE(shell.addSource(first).outcome == platform::SourceOutcome::Applied);
    REQUIRE(shell.addSource(second).outcome == platform::SourceOutcome::Applied);
    const auto duplicate = shell.addSource("HTTPS" + second.substr(5));

    media::SourcesModel restored;
    std::string error;
    const bool loaded = restored.load(path, error);
    CAPTURE(duplicate.outcome == platform::SourceOutcome::Applied);
    CAPTURE(error);
    CAPTURE(restored.needsReset());
    CAPTURE(restored.sources().size());
    REQUIRE(loaded);
    REQUIRE(restored.sources().size() == 2);
    CHECK(restored.sources()[0].uri == first);
    CHECK(restored.sources()[1].uri == second);
}
