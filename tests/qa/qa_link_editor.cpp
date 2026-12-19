#include <doctest.h>

#include <chrono>
#include <string>

#include "platform/shell_runtime.hpp"

/// Enter a signed link using the remote. A diagnostic snapshot taken before
/// Save must keep the signature private while playback still gets the full URL.
TEST_CASE("QA Add Source keeps the signed query out of the editing snapshot") {
    using ui::RemoteKey;
    ui::FrameTime now{};
    platform::ShellRuntime shell(now, "", true);
    const auto press = [&](RemoteKey key) {
        REQUIRE(shell.enqueue(key));
        now += std::chrono::milliseconds(20);
        shell.step(now);
    };
    press(RemoteKey::Enter);
    REQUIRE(shell.route() == "add-source");

    // Follow the displayed keyboard, including its shorter action row.
    const auto typeKey = [&](const std::string& name) {
        const auto id = "text-entry-key-" + name;
        const auto* key = ui::findElement(shell.root(), id);
        REQUIRE_MESSAGE(key, id);
        const auto target = key->rect;
        for (int moves = 0; shell.focusedId() != id && moves < 20; ++moves) {
            const auto* focus = ui::findElement(shell.root(), shell.focusedId());
            REQUIRE(focus);
            if (focus->rect.y != target.y)
                press(focus->rect.y < target.y ? RemoteKey::Down : RemoteKey::Up);
            else
                press(focus->rect.x < target.x ? RemoteKey::Right : RemoteKey::Left);
        }
        REQUIRE(shell.focusedId() == id);
        press(RemoteKey::Enter);
    };
    const std::string uri = "https://cdn.test/movie?sig=qasecret";
    for (char c : uri) {
        const std::string key(1, c);
        // Sym cycles through the two punctuation layers and back to letters.
        for (int i = 0; i < 2 && !ui::findElement(shell.root(), "text-entry-key-" + key); ++i)
            typeKey("symbols");
        typeKey(key);
    }
    const auto editing = shell.snapshot(0, 0);
    REQUIRE(editing.route == "add-source");
    typeKey("done");
    REQUIRE(shell.route() == "home");
    REQUIRE(shell.openSavedSource(uri));
    const auto open = shell.takePendingOpen();
    REQUIRE(open.has_value());
    REQUIRE(open->uri == uri);

    std::string exposedBy;
    for (const auto& element : editing.elements)
        if (element.text.find("qasecret") != std::string::npos) exposedBy = element.id;
    CAPTURE(exposedBy);
    CHECK(exposedBy.empty());
}
