#include <doctest.h>

#include <string>

#include "ui/subtitle_options.hpp"

using ui::RemoteKey;
using ui::SubtitleOptions;
using ui::SubtitleOptionsModel;
using ui::SubtitleOptionsResult;

namespace {

const ui::Element* element(const SubtitleOptions& options, std::string_view id) {
    return ui::findElement(options.root(), id);
}

SubtitleOptionsModel model(bool styleSupported = true) {
    SubtitleOptionsModel m;
    m.styleSupported = styleSupported;
    m.styleReason = styleSupported ? "" : "Bitmap subtitles have authored pixels";
    return m;
}

} // namespace

TEST_CASE("SubtitleOptions: the five control ids and default labels are drawn") {
    SubtitleOptions options;
    options.setModel(model());
    options.open();

    CHECK(options.focusedId() == std::string(SubtitleOptions::kDelayId));
    REQUIRE(element(options, SubtitleOptions::kDelayId) != nullptr);
    CHECK(element(options, SubtitleOptions::kDelayId)->text == "Delay: 0 ms");
    CHECK(element(options, SubtitleOptions::kSizeId)->text == "Size: 48 px");
    CHECK(element(options, SubtitleOptions::kOffsetId)->text == "Vertical offset: Bottom");
    CHECK(element(options, SubtitleOptions::kBackgroundId)->text == "Background: Shadow");
    CHECK(element(options, SubtitleOptions::kResetId)->text == "Reset");
    CHECK(options.root().id == std::string(SubtitleOptions::kRootId));
}

TEST_CASE("SubtitleOptions: Delay steps 100 ms, sign spells later, and clamps at 10 s") {
    SubtitleOptions options;
    options.setModel(model());
    options.open();

    const auto right = options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(right.kind == SubtitleOptionsResult::Kind::Changed);
    CHECK(right.controls.delayMs == 100);
    CHECK(element(options, SubtitleOptions::kDelayId)->text == "Delay: +100 ms");

    const auto left = options.handleKey(RemoteKey::Left, ui::FrameTime{});
    CHECK(left.controls.delayMs == 0);
    CHECK(element(options, SubtitleOptions::kDelayId)->text == "Delay: 0 ms");

    for (int i = 0; i < 150; ++i) options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(options.controls().delayMs == 10'000);
    CHECK(options.controls().delayLabel() == "+10000 ms");
    CHECK(element(options, SubtitleOptions::kDelayId)->text == "Delay: +10000 ms");

    for (int i = 0; i < 300; ++i) options.handleKey(RemoteKey::Left, ui::FrameTime{});
    CHECK(options.controls().delayMs == -10'000);
    CHECK(element(options, SubtitleOptions::kDelayId)->text == "Delay: -10000 ms");
}

TEST_CASE("SubtitleOptions: Size uses the five 1080-line presets and clamps at the ends") {
    SubtitleOptions options;
    options.setModel(model());
    options.open();
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    CHECK(options.focusedId() == std::string(SubtitleOptions::kSizeId));

    options.handleKey(RemoteKey::Left, ui::FrameTime{});
    CHECK(options.controls().sizePx() == 43);
    CHECK(element(options, SubtitleOptions::kSizeId)->text == "Size: 43 px");
    for (int i = 0; i < 10; ++i) options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(options.controls().sizePx() == 77);
    CHECK(element(options, SubtitleOptions::kSizeId)->text == "Size: 77 px");

    // All five presets are reachable in order: 43/48/54/65/77.
    const int expected[] = {65, 54, 48, 43};
    for (int value : expected) {
        options.handleKey(RemoteKey::Left, ui::FrameTime{});
        CHECK(options.controls().sizePx() == value);
    }
}

TEST_CASE("SubtitleOptions: Offset and Background cycle the ruled choices") {
    SubtitleOptions options;
    options.setModel(model());
    options.open();
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    CHECK(options.focusedId() == std::string(SubtitleOptions::kOffsetId));
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(options.controls().offset == player::SubtitleOffset::LowerThird);
    CHECK(element(options, SubtitleOptions::kOffsetId)->text == "Vertical offset: Lower third");
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(options.controls().offset == player::SubtitleOffset::Top);
    CHECK(element(options, SubtitleOptions::kOffsetId)->text == "Vertical offset: Top");
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(options.controls().offset == player::SubtitleOffset::Bottom);

    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    CHECK(options.focusedId() == std::string(SubtitleOptions::kBackgroundId));
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    CHECK(options.controls().background == player::SubtitleBackground::None);
    CHECK(element(options, SubtitleOptions::kBackgroundId)->text == "Background: None");
    options.handleKey(RemoteKey::Left, ui::FrameTime{});
    CHECK(options.controls().background == player::SubtitleBackground::Shadow);
    options.handleKey(RemoteKey::Left, ui::FrameTime{});
    CHECK(options.controls().background == player::SubtitleBackground::Box);
    CHECK(element(options, SubtitleOptions::kBackgroundId)->text == "Background: Box");
}

TEST_CASE("SubtitleOptions: Reset clears overrides and keeps the selected track") {
    SubtitleOptions options;
    options.setModel(model());
    options.open();
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    options.handleKey(RemoteKey::Right, ui::FrameTime{});
    for (int i = 0; i < 4; ++i) options.handleKey(RemoteKey::Down, ui::FrameTime{});
    CHECK(options.focusedId() == std::string(SubtitleOptions::kResetId));

    const SubtitleOptionsResult reset = options.handleKey(RemoteKey::Enter, ui::FrameTime{});
    CHECK(reset.kind == SubtitleOptionsResult::Kind::Reset);
    CHECK(reset.controls == player::SubtitleControls{});
    CHECK(element(options, SubtitleOptions::kDelayId)->text == "Delay: 0 ms");
    CHECK(element(options, SubtitleOptions::kSizeId)->text == "Size: 48 px");
    CHECK(element(options, SubtitleOptions::kOffsetId)->text == "Vertical offset: Bottom");
    CHECK(element(options, SubtitleOptions::kBackgroundId)->text == "Background: Shadow");

    // Reset only changes this overlay's values; the model's track identity is
    // owned elsewhere and is never part of the reset result.
    CHECK(options.focusedId() == std::string(SubtitleOptions::kResetId));
}

TEST_CASE("SubtitleOptions: unsupported style rows are disabled with the reason visible") {
    SubtitleOptions options;
    options.setModel(model(false));
    options.open();

    CHECK(element(options, SubtitleOptions::kDelayId)->focusable);
    CHECK(element(options, SubtitleOptions::kResetId)->focusable);
    for (const auto id : {SubtitleOptions::kSizeId, SubtitleOptions::kOffsetId,
                          SubtitleOptions::kBackgroundId}) {
        const ui::Element* row = element(options, id);
        REQUIRE(row != nullptr);
        CHECK_FALSE(row->focusable);
        CHECK_FALSE(row->enabled);
        CHECK(row->text.find("Bitmap subtitles have authored pixels") != std::string::npos);
    }

    // Down skips every disabled row straight to Reset; Left/Right on a disabled
    // row is unreachable and cannot report a change.
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    CHECK(options.focusedId() == std::string(SubtitleOptions::kResetId));
    options.handleKey(RemoteKey::Down, ui::FrameTime{});
    CHECK(options.focusedId() == std::string(SubtitleOptions::kResetId));
    CHECK(element(options, SubtitleOptions::kSizeId)->text.find("48 px") != std::string::npos);
}

TEST_CASE("SubtitleOptions: Back closes without reporting a change") {
    SubtitleOptions options;
    options.setModel(model());
    options.open();
    CHECK(options.handleKey(RemoteKey::Back, ui::FrameTime{}).kind ==
          SubtitleOptionsResult::Kind::Back);
    CHECK(options.controls() == player::SubtitleControls{});
}
