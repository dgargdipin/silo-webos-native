#include <doctest.h>

#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "ui/ether_settings_screen.hpp"
#include "ui/layout.hpp"

namespace {

using ui::EtherSettingsScreen;
using ui::FrameTime;
using ui::RemoteKey;

const FrameTime kNow{};
// Two character rows plus the TextEntry action row.
constexpr int kGridRows = 3;
constexpr std::string_view kDoneKey = "text-entry-key-done";

void press(EtherSettingsScreen& screen, RemoteKey key) { screen.handleKey(key, kNow); }

void pressRepeated(EtherSettingsScreen& screen, RemoteKey key, int times) {
    for (int i = 0; i < times; ++i) press(screen, key);
}

std::string keyId(char c) { return std::string("text-entry-key-") + c; }

// Remote-only scan: walk the whole grid with arrows until `id` is focused.
bool focusKey(EtherSettingsScreen& screen, const std::string& id) {
    pressRepeated(screen, RemoteKey::Up, kGridRows + 1);
    for (int row = 0; row < kGridRows; ++row) {
        pressRepeated(screen, RemoteKey::Left, ui::TextEntry::kColumns);
        for (int col = 0; col < ui::TextEntry::kColumns; ++col) {
            if (screen.focusedId() == id) return true;
            press(screen, RemoteKey::Right);
        }
        if (row + 1 < kGridRows) press(screen, RemoteKey::Down);
    }
    return screen.focusedId() == id;
}

// Grid activations only: no direct value/caret API is used here.
bool typeChar(EtherSettingsScreen& screen, char c) {
    const std::string id = keyId(c);
    const std::string toggle = std::isalpha(static_cast<unsigned char>(c))
                                   ? "text-entry-key-shift"
                                   : "text-entry-key-symbols";
    for (int i = 0; i < 3 && !ui::findElement(screen.root(), id); ++i) {
        if (!focusKey(screen, toggle)) return false;
        press(screen, RemoteKey::Enter);
    }
    if (!ui::findElement(screen.root(), id)) return false;
    if (!focusKey(screen, id)) return false;
    press(screen, RemoteKey::Enter);
    return true;
}

void typeText(EtherSettingsScreen& screen, std::string_view text) {
    for (char c : text) REQUIRE(typeChar(screen, c));
}

// The grid's Done key leaves the editor without submitting the settings.
void finishEditing(EtherSettingsScreen& screen) {
    REQUIRE(focusKey(screen, std::string(kDoneKey)));
    press(screen, RemoteKey::Enter);
    CHECK(ui::findElement(screen.root(), kDoneKey) == nullptr);
}

std::string elementText(const EtherSettingsScreen& screen, std::string_view id) {
    const ui::Element* e = ui::findElement(screen.root(), id);
    return e ? e->text : std::string("<missing>");
}

void checkSingleFocus(const EtherSettingsScreen& screen) {
    const std::string& id = screen.focusedId();
    REQUIRE_FALSE(id.empty());
    CHECK(ui::findElement(screen.root(), id) != nullptr);
    CHECK(ui::validateElementIds(screen.root())); // ids unique: one match at most
}

} // namespace

TEST_CASE("es ether settings types a url and a token through the grid and submits them") {
    EtherSettingsScreen screen;
    CHECK(screen.focusedId() == "ether-settings-url");
    CHECK(elementText(screen, "ether-settings-url-label") == "Server URL");
    CHECK(elementText(screen, "ether-settings-token-label") == "Access token");
    CHECK(elementText(screen, "ether-settings-error").empty());

    press(screen, RemoteKey::Enter); // edit the URL
    CHECK(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    typeText(screen, "https://host:8090");
    finishEditing(screen);
    CHECK(screen.focusedId() == "ether-settings-url");
    CHECK(elementText(screen, "ether-settings-url-value") == "https://host:8090");
    CHECK(screen.description() == "Ether https://host:8090 (not connected)");

    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "ether-settings-token");
    press(screen, RemoteKey::Enter); // edit the token
    typeText(screen, "s3cret-token");
    finishEditing(screen);
    CHECK(screen.focusedId() == "ether-settings-token");

    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "ether-settings-save");
    const EtherSettingsScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(result.kind == EtherSettingsScreen::Result::Kind::Submit);
    CHECK(result.settings.baseUrl == "https://host:8090");
    CHECK(result.settings.token == "s3cret-token");
    CHECK(elementText(screen, "ether-settings-error").empty());
}

TEST_CASE("es ether settings accepts committed text only while editing and done leaves the field") {
    EtherSettingsScreen screen;
    std::string error;
    CHECK_FALSE(screen.commitText("https://host:8090", true, error));
    CHECK(error == "no text field is active");

    press(screen, RemoteKey::Enter); // edit the URL through the grid
    REQUIRE(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    CHECK(screen.commitText("https://host:8090", false, error));
    CHECK(error.empty());
    CHECK(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    CHECK(ui::findElement(screen.root(), "ether-settings-url-value") == nullptr);
    CHECK(elementText(screen, "text-entry-value") ==
          "https://host:8090" + std::string(1, ui::TextEntry::kCaretMark));
    CHECK(screen.commitText("", true, error)); // Done with no further text
    CHECK(screen.focusedId() == "ether-settings-url");
    CHECK(elementText(screen, "ether-settings-url-value") == "https://host:8090");

    press(screen, RemoteKey::Down);
    press(screen, RemoteKey::Enter); // edit the token
    REQUIRE(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    CHECK(screen.commitText("tok-9a", false, error));
    CHECK(elementText(screen, "text-entry-value") == "******|");
    CHECK(screen.commitText("", true, error));
    CHECK(screen.focusedId() == "ether-settings-token");
    CHECK(elementText(screen, "ether-settings-token-value") == "******");

    const std::string tooLong(ui::TextEntry::kMaxLength + 1, 'x');
    press(screen, RemoteKey::Enter);
    CHECK_FALSE(screen.commitText(tooLong, true, error));
    CHECK(error == "Committed text is too long");
    CHECK(screen.focusedId().rfind("text-entry-key-", 0) == 0);
    CHECK(elementText(screen, "text-entry-error") == error);
    // A failed commit left the editor open and the value unchanged.
    CHECK(elementText(screen, "text-entry-value") == "******|");
    CHECK(elementText(screen, "ether-settings-token-value") == "<missing>");
}

TEST_CASE("es ether settings refuses an invalid url inline and keeps the field") {
    struct Case {
        std::string baseUrl;
        std::string needle;
    };
    const Case cases[] = {
        {"ftp://host:8090", "scheme"},
        {"https://alice:s3cret@host:8090", "userinfo"},
        {"https://host:8090/silo?x=1", "query"},
    };
    for (const Case& c : cases) {
        CAPTURE(c.baseUrl);
        EtherSettingsScreen screen({.baseUrl = c.baseUrl, .token = "s3cret-token"});
        press(screen, RemoteKey::Down); // token
        press(screen, RemoteKey::Down); // save
        REQUIRE(screen.focusedId() == "ether-settings-save");

        const EtherSettingsScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
        CHECK(result.kind == EtherSettingsScreen::Result::Kind::None);
        CHECK(result.settings.baseUrl.empty());
        CHECK(result.settings.token.empty());
        // The exact reason is inline, and focus returns to the refused field.
        CHECK(elementText(screen, "ether-settings-error").find(c.needle) != std::string::npos);
        CHECK(screen.focusedId() == "ether-settings-url");
        // Nothing typed is cleared, including the masked token.
        CHECK(elementText(screen, "ether-settings-url-value") == c.baseUrl);
        CHECK(elementText(screen, "ether-settings-token-value") == std::string(12, '*'));

        // Recovery through the remote: clear the URL, type a valid one, save.
        press(screen, RemoteKey::Enter); // edit the URL (focus stayed on it)
        REQUIRE(focusKey(screen, "text-entry-key-clear"));
        press(screen, RemoteKey::Enter);
        CHECK(elementText(screen, "ether-settings-error").empty()); // stale reason gone
        typeText(screen, "https://host:8090");
        finishEditing(screen);
        press(screen, RemoteKey::Down); // token
        press(screen, RemoteKey::Down); // save
        REQUIRE(screen.focusedId() == "ether-settings-save");
        const EtherSettingsScreen::Result retry = screen.handleKey(RemoteKey::Enter, kNow);
        CHECK(retry.kind == EtherSettingsScreen::Result::Kind::Submit);
        CHECK(retry.settings.baseUrl == "https://host:8090");
    }
}

TEST_CASE("es ether settings never renders the token in clear") {
    const std::string token = "s3cret-token";
    EtherSettingsScreen screen({.baseUrl = "https://host:8090", .token = token});
    CHECK(elementText(screen, "ether-settings-token-value") == std::string(token.size(), '*'));
    CHECK(screen.description().find(token) == std::string::npos);

    // No element text anywhere on the route holds the credential.
    ui::visitPreorder(screen.root(), [&](const ui::Element& element, const ui::Element*) {
        CHECK_MESSAGE(element.text.find(token) == std::string::npos, element.id);
        CHECK_MESSAGE(element.text.find("s3cret") == std::string::npos, element.id);
    });

    // The masked field still masks while it is being edited...
    press(screen, RemoteKey::Down); // token
    press(screen, RemoteKey::Enter);
    const std::string shown = elementText(screen, "text-entry-value");
    CHECK(shown == std::string(token.size(), '*') + ui::TextEntry::kCaretMark);
    finishEditing(screen);

    // ...and Submit still reports the real value.
    press(screen, RemoteKey::Down);
    REQUIRE(screen.focusedId() == "ether-settings-save");
    const EtherSettingsScreen::Result result = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(result.kind == EtherSettingsScreen::Result::Kind::Submit);
    CHECK(result.settings.token == token);
}

TEST_CASE("es ether settings description names the server without the credential") {
    EtherSettingsScreen fresh;
    CHECK(fresh.description() == "Ether not configured (not connected)");

    EtherSettingsScreen screen({.baseUrl = "https://host:8090/silo/", .token = "s3cret-token"});
    CHECK(screen.description() == "Ether https://host:8090/silo (not connected)");
    CHECK(screen.description().find("s3cret") == std::string::npos);

    EtherSettingsScreen refused({.baseUrl = "ftp://host", .token = "s3cret-token"});
    CHECK(refused.description() == "Ether settings need a valid URL (not connected)");
    CHECK(refused.description().find("s3cret") == std::string::npos);
}

TEST_CASE("es ether settings clears server and token when the URL is empty") {
    // With the server field empty, Save is the explicit clear: the token is
    // cleared with it so no credential remains without a server.
    EtherSettingsScreen screen({.baseUrl = "", .token = "s3cret-token"});
    press(screen, RemoteKey::Down); // token
    press(screen, RemoteKey::Down); // save
    REQUIRE(screen.focusedId() == "ether-settings-save");
    const EtherSettingsScreen::Result cleared = screen.handleKey(RemoteKey::Enter, kNow);
    CHECK(cleared.kind == EtherSettingsScreen::Result::Kind::Submit);
    CHECK(cleared.settings.baseUrl.empty());
    CHECK(cleared.settings.token.empty());
    CHECK(elementText(screen, "ether-settings-error").empty());
    CHECK(screen.description() == "Ether not configured (not connected)");
    CHECK(screen.description().find("s3cret") == std::string::npos);
}

TEST_CASE("es ether settings Back closes the keyboard before cancelling the settings draft") {
    EtherSettingsScreen screen;
    CHECK(screen.focusedId() == "ether-settings-url");
    press(screen, RemoteKey::Down);
    CHECK(screen.focusedId() == "ether-settings-token");
    press(screen, RemoteKey::Down);
    CHECK(screen.focusedId() == "ether-settings-save");
    press(screen, RemoteKey::Right);
    CHECK(screen.focusedId() == "ether-settings-cancel");
    press(screen, RemoteKey::Right); // clamps at the right edge
    CHECK(screen.focusedId() == "ether-settings-cancel");
    press(screen, RemoteKey::Left);
    CHECK(screen.focusedId() == "ether-settings-save");
    press(screen, RemoteKey::Up);
    CHECK(screen.focusedId() == "ether-settings-token");
    press(screen, RemoteKey::Up);
    CHECK(screen.focusedId() == "ether-settings-url");
    press(screen, RemoteKey::Up); // clamps at the top
    CHECK(screen.focusedId() == "ether-settings-url");
    checkSingleFocus(screen);

    // Back cancels from the parent field list and actions.
    const EtherSettingsScreen::Result fieldBack = screen.handleKey(RemoteKey::Back, kNow);
    CHECK(fieldBack.kind == EtherSettingsScreen::Result::Kind::Cancel);
    CHECK(fieldBack.settings.baseUrl.empty());

    press(screen, RemoteKey::Down);
    press(screen, RemoteKey::Down);
    press(screen, RemoteKey::Right);
    const EtherSettingsScreen::Result actionBack = screen.handleKey(RemoteKey::Back, kNow);
    CHECK(actionBack.kind == EtherSettingsScreen::Result::Kind::Cancel);

    press(screen, RemoteKey::Up);
    press(screen, RemoteKey::Enter); // edit the token field
    typeText(screen, "abc");
    checkSingleFocus(screen);
    const EtherSettingsScreen::Result gridBack = screen.handleKey(RemoteKey::Back, kNow);
    CHECK(gridBack.kind == EtherSettingsScreen::Result::Kind::None);
    CHECK(gridBack.settings.token.empty());
    CHECK(screen.focusedId() == "ether-settings-token");
    CHECK(elementText(screen, "ether-settings-token-value") == "***");
    CHECK(ui::findElement(screen.root(), "text-entry") == nullptr);
    press(screen, RemoteKey::Enter); // the draft is still there when reopened
    CHECK(elementText(screen, "text-entry-value") == std::string("***") + ui::TextEntry::kCaretMark);
    finishEditing(screen);
    CHECK(screen.focusedId() == "ether-settings-token");
    CHECK(elementText(screen, "ether-settings-token-value") == "***");
    CHECK(screen.handleKey(RemoteKey::Back, kNow).kind ==
          EtherSettingsScreen::Result::Kind::Cancel);

    // The Cancel button is a Cancel too, never a Submit.
    EtherSettingsScreen cancelScreen;
    press(cancelScreen, RemoteKey::Down);
    press(cancelScreen, RemoteKey::Down);
    press(cancelScreen, RemoteKey::Right);
    REQUIRE(cancelScreen.focusedId() == "ether-settings-cancel");
    const EtherSettingsScreen::Result cancel = cancelScreen.handleKey(RemoteKey::Enter, kNow);
    CHECK(cancel.kind == EtherSettingsScreen::Result::Kind::Cancel);
    CHECK(cancel.settings.baseUrl.empty());
}

TEST_CASE("es Ether keyboard has an exclusive fully visible layout at Standard and Large text") {
    struct Restore {
        ui::theme::DisplaySettings value = ui::theme::displaySettings();
        ~Restore() { ui::theme::setDisplaySettings(value); }
    } restore;
    for (auto size : {ui::theme::TextSizePreset::Normal, ui::theme::TextSizePreset::Large}) {
        CAPTURE(static_cast<int>(size));
        ui::theme::setDisplaySettings({.textSize = size});
        EtherSettingsScreen screen({.baseUrl = "https://host:8090", .token = "private-test-token"});
        for (const std::string_view fieldId : {"ether-settings-url", "ether-settings-token"}) {
            CAPTURE(fieldId);
            REQUIRE(screen.focusedId() == fieldId);
            press(screen, RemoteKey::Enter);
            CHECK(ui::findElement(screen.root(), "ether-settings-fields") == nullptr);
            CHECK(ui::findElement(screen.root(), "ether-settings-save") == nullptr);
            CHECK(ui::findElement(screen.root(), "ether-settings-cancel") == nullptr);
            CHECK(ui::findElement(screen.root(), "ether-settings-display") == nullptr);
            const ui::Element* editor = ui::findElement(screen.root(), "text-entry");
            REQUIRE(editor != nullptr);
            const ui::Element* toolbar = ui::findElement(screen.root(), "text-entry-row-2");
            REQUIRE(toolbar != nullptr);
            CHECK(ui::intersect(toolbar->rect, editor->rect) == toolbar->rect);
            CHECK(toolbar->rect.y + toolbar->rect.h <= ui::theme::kCanvasHeight);
            REQUIRE(toolbar->children.size() == 8);

            std::vector<ui::Rect> keyRects;
            ui::visitPreorder(screen.root(), [&](const ui::Element& element, const ui::Element*) {
                CHECK(element.text.find("private-test-token") == std::string::npos);
                if (!element.id.starts_with("text-entry-key-")) return;
                CAPTURE(element.id);
                CHECK(element.focusable);
                CHECK(element.enabled);
                CHECK(element.visible);
                CHECK(element.rect.w > 0);
                CHECK(element.rect.h > 0);
                CHECK(ui::intersect(element.rect, editor->rect) == element.rect);
                CHECK(ui::intersect(element.rect, element.clip) == element.rect);
                for (const auto& prior : keyRects) {
                    const auto overlap = ui::intersect(prior, element.rect);
                    CHECK((overlap.w == 0 || overlap.h == 0));
                }
                keyRects.push_back(element.rect);
            });
            REQUIRE(keyRects.size() == 34);
            REQUIRE(focusKey(screen, std::string(kDoneKey)));
            const auto done = screen.handleKey(RemoteKey::Enter, kNow);
            CHECK(done.kind == EtherSettingsScreen::Result::Kind::None);
            CHECK(screen.focusedId() == fieldId);
            CHECK(ui::findElement(screen.root(), "ether-settings-save") != nullptr);
            CHECK(ui::findElement(screen.root(), kDoneKey) == nullptr);
            if (fieldId == "ether-settings-url") press(screen, RemoteKey::Down);
        }
    }
}

TEST_CASE("es ether settings keeps exactly one focus target in the tree") {
    EtherSettingsScreen screen;
    for (auto id : {"ether-settings-url", "ether-settings-token", "ether-settings-save",
                    "ether-settings-cancel"}) {
        const ui::Element* action = ui::findElement(screen.root(), id);
        REQUIRE(action != nullptr);
        CHECK(action->visible);
        CHECK(action->focusable);
    }
    checkSingleFocus(screen);

    const RemoteKey keys[] = {RemoteKey::Down, RemoteKey::Down, RemoteKey::Right, RemoteKey::Up,
                              RemoteKey::Left, RemoteKey::Up, RemoteKey::Enter, RemoteKey::Right,
                              RemoteKey::Left, RemoteKey::Down, RemoteKey::Enter};
    for (RemoteKey key : keys) {
        press(screen, key);
        checkSingleFocus(screen);
    }
}

TEST_CASE("es ether settings display presets change tokens and cancel restores") {
    const ui::theme::DisplaySettings original = ui::theme::displaySettings();
    struct Restore {
        ui::theme::DisplaySettings value;
        ~Restore() { ui::theme::setDisplaySettings(value); }
    } restore{original};
    ui::theme::setDisplaySettings({});

    EtherSettingsScreen screen;
    press(screen, RemoteKey::Down); // token
    press(screen, RemoteKey::Down); // save
    press(screen, RemoteKey::Down); // text size
    REQUIRE(screen.focusedId() == EtherSettingsScreen::kTextSizeId);
    CHECK(elementText(screen, EtherSettingsScreen::kTextSizeId).find("Normal") !=
          std::string::npos);
    press(screen, RemoteKey::Enter);
    CHECK(ui::theme::largeText());
    CHECK(ui::theme::typeScale(20) == 25);
    CHECK(elementText(screen, EtherSettingsScreen::kTextSizeId).find("Large") !=
          std::string::npos);

    press(screen, RemoteKey::Right);
    REQUIRE(screen.focusedId() == EtherSettingsScreen::kContrastId);
    press(screen, RemoteKey::Enter);
    CHECK(ui::theme::highContrast());
    CHECK(ui::theme::textPrimary() == ui::Rgb{255, 255, 255});
    CHECK(elementText(screen, EtherSettingsScreen::kContrastId).find("High") !=
          std::string::npos);

    press(screen, RemoteKey::Right);
    REQUIRE(screen.focusedId() == EtherSettingsScreen::kReduceMotionId);
    press(screen, RemoteKey::Enter);
    CHECK(ui::theme::reducedMotion());
    CHECK(ui::theme::motionDurationMs(120) == 0);

    // Back cancels the draft and reverts the previewed tokens.
    const EtherSettingsScreen::Result cancelled = screen.handleKey(RemoteKey::Back, kNow);
    CHECK(cancelled.kind == EtherSettingsScreen::Result::Kind::Cancel);
    CHECK(ui::theme::displaySettings() == original);

    // Submit keeps the previewed preset and reports it in the result.
    EtherSettingsScreen submitScreen;
    press(submitScreen, RemoteKey::Down);
    press(submitScreen, RemoteKey::Down);
    press(submitScreen, RemoteKey::Down);
    press(submitScreen, RemoteKey::Enter); // Large
    press(submitScreen, RemoteKey::Up);    // save
    REQUIRE(submitScreen.focusedId() == "ether-settings-save");
    const EtherSettingsScreen::Result submitted = submitScreen.handleKey(RemoteKey::Enter, kNow);
    CHECK(submitted.kind == EtherSettingsScreen::Result::Kind::Submit);
    CHECK(submitted.display.textSize == ui::theme::TextSizePreset::Large);
    CHECK(ui::theme::largeText());
}
