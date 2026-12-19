#include <doctest.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "media/redact.hpp"
#include "platform/shell_runtime.hpp"
#include "ui/add_source_screen.hpp"
#include "ui/shell_paint.hpp"

/// Correct the last character of a long signed URL with Bksp on the remote.
/// The edited line must give visible feedback even when the link overflows.
TEST_CASE("QA backspacing a long signed link changes the painted entry") {
    ui::TextEngine font;
    REQUIRE(font.setFontFile(SILO_FIXTURE_DIR "/DejaVuSans.ttf"));
    font.setPixelSize(28);
    const auto backspace = [&](const std::string& uri) {
        ui::AddSourceScreen screen(uri);
        for (auto key : {ui::RemoteKey::Down, ui::RemoteKey::Down,
                         ui::RemoteKey::Right, ui::RemoteKey::Right})
            screen.handleKey(key, {});
        REQUIRE(screen.focusedId() == "text-entry-key-backspace");
        const auto paintLine = [&] {
            const auto* line = ui::findElement(screen.root(), "text-entry-value");
            REQUIRE(line);
            REQUIRE(line->visible);
            ui::FramePainter painter;
            painter.beginFrame();
            painter.append(*line, {.engine = &font});
            const auto frame = painter.finish();
            REQUIRE_MESSAGE(painter.textOk(), painter.textError());
            REQUIRE_FALSE(frame.glyphs.empty());
            return std::vector<ui::GlyphQuad>(frame.glyphs.begin(), frame.glyphs.end());
        };
        const auto before = paintLine();
        screen.handleKey(ui::RemoteKey::Enter, {});
        REQUIRE(screen.draft() == uri.substr(0, uri.size() - 1));
        const auto after = paintLine();
        CAPTURE(uri.size());
        CAPTURE(screen.draft().size());
        CAPTURE(before.size());
        CAPTURE(after.size());
        const bool changed = before != after;
        CHECK(changed);
    };
    backspace("https://cdn.test/film.mkv?sig=xy");
    backspace("https://cdn.test/film.mkv?expires=1900000000&sig=" + std::string(160, 'a') + "y");
}

/// After upgrading, a checkpoint for episode one has only its redacted URL.
/// Choose episode two from Recently Added. Both links redact to the same text.
TEST_CASE("QA Recently Added cannot assign a legacy resume point to both episodes") {
    using ui::RemoteKey;
    using namespace std::chrono_literals;
    const std::string first = "https://cdn.test/download?filename=E01.mkv&sig=QA_ONE";
    const std::string second = "https://cdn.test/download?filename=E02.mkv&sig=QA_TWO";
    REQUIRE(media::redactUri(first) == media::redactUri(second));
    auto library = std::make_shared<media::LibraryStore>();
    library->recordProgress("episode-one", "E01", media::redactUri(first),
                            media::IdentityStrength::Verified, 900'000'000'000,
                            2700'000'000'000, 1000);
    ui::FrameTime now{};
    platform::ShellRuntime shell(now);
    shell.setLibrary(library);
    for (const auto& uri : {first, second}) {
        std::string error;
        REQUIRE_MESSAGE(shell.submit(platform::ShellRuntime::CommandOp::AddSource,
                                     RemoteKey::Enter, uri, error) != 0, error);
        shell.step(now += 20ms);
    }
    const auto press = [&](RemoteKey key) {
        REQUIRE(shell.enqueue(key));
        shell.step(now += 20ms);
    };
    const auto label = [&](const char* id) {
        const auto* e = ui::findElement(shell.root(), id);
        REQUIRE(e);
        REQUIRE(e->visible);
        return e->text;
    };
    REQUIRE(shell.focusedId() == "home-cw-0");
    press(RemoteKey::Down);
    REQUIRE(shell.focusedId() == "home-ra-0");
    press(RemoteKey::Enter);
    const auto title = label("detail-title");
    REQUIRE(title.find("E02") != std::string::npos);
    const auto button = label("detail-play");
    press(RemoteKey::Enter);
    const auto play = shell.takePendingPlay();
    REQUIRE(play);
    REQUIRE(play->source.uri == second);
    CAPTURE(title);
    CAPTURE(button);
    CAPTURE(play->checkpointNs.value_or(-1));
    CHECK_FALSE(button.starts_with("Resume"));
    CHECK_FALSE(play->intent == media::PlayIntent::ResumeExact);
    CHECK_FALSE(play->checkpointNs.has_value());
}
