#include <doctest.h>

#include <chrono>
#include <string>

#include "platform/shell_runtime.hpp"

/// A viewer correcting a link sees Del at the end of the draft. A final
/// Right repeat arrives with OK. Clear must be displayed before it can
/// erase the entire entry. Del at the end would leave the text intact.
TEST_CASE("QA an unseen Clear key cannot erase the Add Source draft") {
    using namespace std::chrono_literals;
    using ui::RemoteKey;
    ui::FrameTime now{};
    platform::ShellRuntime shell(now);
    const auto press = [&](RemoteKey key) {
        REQUIRE(shell.enqueue(key));
        shell.step(now += 50ms);
    };
    press(RemoteKey::Enter);
    REQUIRE(shell.route() == "add-source");
    // Start entering the scheme on the real keyboard, one tap per frame.
    for (int i = 0; i < 7; ++i) press(RemoteKey::Right);
    REQUIRE(shell.focusedId() == "text-entry-key-h");
    press(RemoteKey::Enter);
    press(RemoteKey::Down);
    press(RemoteKey::Left);
    REQUIRE(shell.focusedId() == "text-entry-key-t");
    press(RemoteKey::Enter);
    press(RemoteKey::Enter);
    for (int i = 0; i < 4; ++i) press(RemoteKey::Left);
    REQUIRE(shell.focusedId() == "text-entry-key-p");
    press(RemoteKey::Enter);
    press(RemoteKey::Down);
    press(RemoteKey::Right);
    const auto shown = shell.focusedId();
    REQUIRE(shown == "text-entry-key-delete");
    const auto line = [&] {
        const auto* value = ui::findElement(shell.root(), "text-entry-value");
        REQUIRE(value);
        REQUIRE(value->visible);
        return value->text;
    };
    const auto before = line();
    REQUIRE(before == "http|");
    REQUIRE(shell.enqueue(RemoteKey::Right));
    REQUIRE(shell.enqueue(RemoteKey::Enter));
    shell.step(now += 200ms);
    CAPTURE(shown);
    CAPTURE(shell.focusedId());
    CHECK(line() == before);
}
