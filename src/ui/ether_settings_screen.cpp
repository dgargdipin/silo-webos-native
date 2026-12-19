#include "ui/ether_settings_screen.hpp"

#include <utility>

#include "ui/layout.hpp"
#include "ui/strings.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

const std::string kUrlId = "ether-settings-url";
const std::string kTokenId = "ether-settings-token";
const std::string kErrorId = "ether-settings-error";
const std::string kSaveId = "ether-settings-save";
const std::string kCancelId = "ether-settings-cancel";
const std::string kTextSizeRowId = std::string(EtherSettingsScreen::kTextSizeId);
const std::string kContrastRowId = std::string(EtherSettingsScreen::kContrastId);
const std::string kReduceMotionRowId = std::string(EtherSettingsScreen::kReduceMotionId);
constexpr std::string_view kUrlHint = "https://host:8090 or https://host:8090/silo";
constexpr std::string_view kTokenHint = "access token from the Ether server";

Direction directionOf(RemoteKey key) {
    switch (key) {
        case RemoteKey::Up: return Direction::Up;
        case RemoteKey::Down: return Direction::Down;
        case RemoteKey::Left: return Direction::Left;
        default: return Direction::Right;
    }
}

Element label(std::string id, std::string text, int basePx, TextRole role = TextRole::Body,
              bool wrap = false, int maxLines = 1, int boxBase = 0) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    const int box = boxBase > 0 ? boxBase : basePx;
    e.style.height = AxisSize{theme::typeScale(box)};
    e.style.text = theme::roleStyle(role, basePx, wrap, maxLines);
    return e;
}

// One labelled field; the row itself is the focus target so a directional key
// lands on the whole field, not on its label or value.
Element field(const std::string& id, std::string_view name, std::string value) {
    Element e;
    e.id = id;
    e.style.flow = Flow::Column;
    e.style.gap = 4;
    e.focusable = true;
    e.style.text = theme::roleStyle(TextRole::Control, 26);
    e.children.push_back(label(id + "-label", std::string(name), 28, TextRole::Caption));
    e.children.push_back(label(id + "-value", std::move(value), 36, TextRole::Body));
    return e;
}

Element actionButton(std::string_view id, std::string_view text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::string(id);
    e.text = std::string(text);
    e.focusable = true;
    e.style.width = AxisSize{160};
    e.style.height = AxisSize{56};
    e.style.text = theme::roleStyle(TextRole::Control, 24);
    return e;
}

} // namespace

EtherSettingsScreen::EtherSettingsScreen(ether::EtherSettings initial)
    : url_(std::move(initial.baseUrl)),
      token_(std::move(initial.token)),
      originalDisplay_(theme::displaySettings()),
      display_(theme::displaySettings()) {
    url_.setHint(std::string(kUrlHint));
    token_.setHint(std::string(kTokenHint));
    token_.setMasked(true);

    graph_.landingOrder = {kUrlId, kTokenId, kSaveId, kCancelId, kTextSizeRowId, kContrastRowId,
                           kReduceMotionRowId};
    graph_.neighbors[kUrlId].down = kTokenId;
    graph_.neighbors[kTokenId].up = kUrlId;
    graph_.neighbors[kTokenId].down = kSaveId;
    graph_.neighbors[kSaveId].up = kTokenId;
    graph_.neighbors[kSaveId].right = kCancelId;
    graph_.neighbors[kSaveId].down = kTextSizeRowId;
    graph_.neighbors[kCancelId].up = kTokenId;
    graph_.neighbors[kCancelId].left = kSaveId;
    graph_.neighbors[kCancelId].down = kTextSizeRowId;
    graph_.neighbors[kTextSizeRowId].up = kSaveId;
    graph_.neighbors[kTextSizeRowId].left = kCancelId;
    graph_.neighbors[kTextSizeRowId].right = kContrastRowId;
    graph_.neighbors[kContrastRowId].up = kSaveId;
    graph_.neighbors[kContrastRowId].left = kTextSizeRowId;
    graph_.neighbors[kContrastRowId].right = kReduceMotionRowId;
    graph_.neighbors[kReduceMotionRowId].up = kSaveId;
    graph_.neighbors[kReduceMotionRowId].left = kContrastRowId;
    rebuild();
}

const std::string& EtherSettingsScreen::focusedId() const {
    return area_ == Area::Editing ? activeEntry().focusedId() : focus_.focusedId();
}

ether::EtherSettings EtherSettingsScreen::current() const {
    ether::EtherSettings settings;
    settings.baseUrl = url_.value();
    settings.token = token_.value();
    return settings;
}

std::string EtherSettingsScreen::shownValue(const TextEntry& entry) const {
    if (!entry.masked()) return entry.value();
    std::string out; // one '*' per code point: length only, never the value
    for (char c : entry.value())
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) out += '*';
    return out;
}

std::string EtherSettingsScreen::description() const {
    const ether::SettingsCheck check = ether::checkSettings(current());
    const std::string where = url_.value().empty() ? "not configured"
                              : check.ok          ? check.normalizedBaseUrl
                                                  : "settings need a valid URL";
    return "Ether " + where + " (not connected)";
}

EtherSettingsScreen::Result EtherSettingsScreen::submit() {
    ether::EtherSettings settings = current();
    if (settings.baseUrl.find_first_not_of(" \t\r\n") == std::string::npos) {
        // An empty server is the explicit clear: the token is cleared with it,
        // so no credential is left behind without a server to send it to.
        settings.baseUrl.clear();
        settings.token.clear();
        error_.clear();
        rebuild();
        return Result{Result::Kind::Submit, settings, display_};
    }
    const ether::SettingsCheck check = ether::checkSettings(settings);
    if (!check.ok) {
        error_ = check.reason; // the exact reason, inline
        area_ = Area::Fields;
        focus_.restore(root_, graph_, kUrlId); // the refused setting is the URL
        rebuild();
        return {};
    }
    error_.clear();
    rebuild();
    return Result{Result::Kind::Submit, settings, display_};
}

void EtherSettingsScreen::closeEditor() {
    area_ = Area::Fields;
    rebuild();
    focus_.restore(root_, graph_, editingToken_ ? kTokenId : kUrlId);
}

bool EtherSettingsScreen::commitText(std::string_view text, bool done, std::string& error) {
    if (area_ != Area::Editing) {
        error = "no text field is active";
        return false;
    }
    TextEntry& entry = editingToken_ ? token_ : url_;
    if (!entry.commitUtf8(text, error)) {
        rebuild();
        return false;
    }
    error.clear();
    if (done) closeEditor();
    else rebuild();
    return true;
}

EtherSettingsScreen::Result EtherSettingsScreen::handleKey(RemoteKey key, FrameTime now) {
    if (key == RemoteKey::Back) {
        if (area_ == Area::Editing) {
            closeEditor(); // dismiss only the visible keyboard, not the draft
            return {};
        }
        // Back on the parent cancels the draft and any display preview.
        theme::setDisplaySettings(originalDisplay_);
        display_ = originalDisplay_;
        return Result{Result::Kind::Cancel, {}};
    }

    if (area_ == Area::Editing) {
        TextEntry& entry = editingToken_ ? token_ : url_;
        const std::string before = entry.value();
        const TextEntry::Result result = entry.handleKey(key, now);
        if (entry.value() != before) error_.clear(); // a new edit dismisses the old reason
        if (result == TextEntry::Result::Submitted) closeEditor();
        else rebuild();
        return {};
    }

    switch (key) {
        case RemoteKey::Enter: {
            const std::string id = focus_.focusedId();
            if (id == kSaveId) return submit();
            if (id == kCancelId) {
                theme::setDisplaySettings(originalDisplay_);
                display_ = originalDisplay_;
                return Result{Result::Kind::Cancel, {}};
            }
            if (id == kTextSizeRowId) {
                display_.textSize = display_.textSize == theme::TextSizePreset::Normal
                                        ? theme::TextSizePreset::Large
                                        : theme::TextSizePreset::Normal;
                theme::setDisplaySettings(display_);
                rebuild();
                return {};
            }
            if (id == kContrastRowId) {
                display_.contrast = display_.contrast == theme::ContrastPreset::Normal
                                        ? theme::ContrastPreset::High
                                        : theme::ContrastPreset::Normal;
                theme::setDisplaySettings(display_);
                rebuild();
                return {};
            }
            if (id == kReduceMotionRowId) {
                display_.reducedMotion = !display_.reducedMotion;
                theme::setDisplaySettings(display_);
                rebuild();
                return {};
            }
            editingToken_ = id == kTokenId;
            area_ = Area::Editing;
            rebuild();
            return {};
        }
        case RemoteKey::Up:
        case RemoteKey::Down:
        case RemoteKey::Left:
        case RemoteKey::Right: {
            if (!focus_.move(root_, graph_, directionOf(key))) return {};
            const std::string& id = focus_.focusedId();
            area_ = id == kSaveId || id == kCancelId || id == kTextSizeRowId || id == kContrastRowId ||
                            id == kReduceMotionRowId
                        ? Area::Actions
                        : Area::Fields;
            return {};
        }
        default:
            return {};
    }
}

void EtherSettingsScreen::rebuild() {
    root_ = Element{};
    root_.id = "ether-settings-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, 88, 88, 0};
    root_.style.gap = 24;

    Element errorLabel = label(kErrorId, error_, 28, TextRole::Body);
    errorLabel.style.text.color = theme::textMuted();
    if (area_ == Area::Editing) {
        root_.children.push_back(label("ether-settings-title",
                                      editingToken_ ? "Edit access token" : "Edit server URL",
                                      48, TextRole::Heading));
        root_.children.push_back(std::move(errorLabel));
        Element grid = activeEntry().root();
        grid.style.padding = Insets{};
        // Reserve the complete, already laid-out TextEntry content (value,
        // hint and every key row) rather than sharing a flex-height slot with
        // the parent form. Its toolbar must never spill into a sibling.
        const Rect& first = grid.children.front().rect;
        const Rect& last = grid.children.back().rect;
        grid.style.height = AxisSize{last.y + last.h - first.y};
        grid.style.clipChildren = true;
        root_.children.push_back(std::move(grid));
        solveLayout(root_, LayoutConstraints{theme::kCanvasWidth, theme::kCanvasHeight});
        return;
    }

    root_.children.push_back(label("ether-settings-title", "Ether server", 48, TextRole::Heading));

    Element fields;
    fields.id = "ether-settings-fields";
    fields.style.flow = Flow::Column;
    fields.style.gap = 12;
    fields.children.push_back(field(kUrlId, "Server URL", shownValue(url_)));
    fields.children.push_back(field(kTokenId, "Access token", shownValue(token_)));
    root_.children.push_back(std::move(fields));
    root_.children.push_back(std::move(errorLabel));

    Element actions;
    actions.id = "ether-settings-actions";
    actions.style.flow = Flow::Row;
    actions.style.gap = 16;
    actions.style.height = AxisSize{56};
    actions.children.push_back(actionButton(kSaveId, "Save"));
    actions.children.push_back(actionButton(kCancelId, "Cancel"));
    root_.children.push_back(std::move(actions));

    Element display;
    display.id = "ether-settings-display";
    display.style.flow = Flow::Column;
    display.style.gap = 8;
    display.children.push_back(label("ether-settings-display-title", "Display", 28, TextRole::Heading));
    auto displayButton = [](std::string_view id, std::string text) {
        Element e;
        e.type = ElementType::Button;
        e.id = std::string(id);
        e.text = std::move(text);
        e.focusable = true;
        e.style.width = AxisSize{420};
        e.style.height = AxisSize{56};
        e.style.text = theme::roleStyle(TextRole::Control, 22);
        return e;
    };
    display.children.push_back(displayButton(
        kTextSizeRowId,
        std::string(strings::kDisplayTextSize) + ": " +
            std::string(display_.textSize == theme::TextSizePreset::Large ? strings::kPresetLarge
                                                                          : strings::kPresetNormal)));
    display.children.push_back(displayButton(
        kContrastRowId,
        std::string(strings::kDisplayContrast) + ": " +
            std::string(display_.contrast == theme::ContrastPreset::High ? strings::kPresetHigh
                                                                        : strings::kPresetNormal)));
    display.children.push_back(displayButton(
        kReduceMotionRowId,
        std::string(strings::kDisplayReduceMotion) + ": " +
            std::string(display_.reducedMotion ? strings::kPresetOn : strings::kPresetOff)));
    root_.children.push_back(std::move(display));

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.reconcile(root_, graph_);
}

} // namespace ui
