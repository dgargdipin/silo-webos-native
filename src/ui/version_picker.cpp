#include "ui/version_picker.hpp"

#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 76;

} // namespace

Element VersionPicker::rowElement(int index) const {
    const VersionRow& row = rows_[index];
    Element e;
    e.id = rowIdFor(row.id);
    e.text = row.label;
    if (row.available) {
        if (row.label.starts_with("Auto \xC2\xB7 ")) e.displayText = "Automatic  \xC2\xB7  Best available quality";
        if (row.label.starts_with("Find all versions \xC2\xB7 ")) e.displayText = "Browse all versions";
    }
    e.style.height = AxisSize{kRowHeight};
    e.style.radius = 16;
    e.style.decoration = Decoration::Glass;
    e.style.focusStyle = FocusStyle::LuminousGlass;
    e.style.opacity = row.available ? 14 : 132;
    e.style.borderColor = Rgb{255, 255, 255};
    e.style.borderAlpha = row.available ? 22 : 20;
    e.style.borderWidth = 1;
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 20, true, 2);
    if (row.available) {
        e.type = ElementType::Button;
        e.focusable = true;
        e.style.background = Rgb{255, 255, 255};
    } else if (row.reason == "loading" || row.reason == "ether_catalogue_no_versions") {
        // Compact frosted status pill rather than a dead full-width bar.
        e.type = ElementType::Label;
        e.style.width = AxisSize{480};
        e.style.height = AxisSize{60};
        e.style.radius = 30;
        e.style.centered = true;
        e.style.background = Rgb{24, 28, 40};
        e.style.opacity = 185;
        e.style.borderAlpha = 28;
        e.style.text.color =
            row.reason == "loading" ? Rgb{202, 212, 232} : Rgb{166, 174, 190};
    } else {
        e.type = ElementType::Label;
        e.style.background = Rgb{30, 34, 44};
        e.style.text.color = Rgb{182, 190, 204};
        const std::string friendlyReason =
            row.reason == "ether_playback_requires_session"
                ? std::string("Direct play unavailable \xE2\x80\x94 sign in or reconnect Ether")
                : (row.reason.empty() ? std::string("Unavailable") : row.reason);
        const std::size_t nl = row.label.find('\n');
        const std::string head = nl == std::string::npos ? row.label : row.label.substr(0, nl);
        e.displayText = head + "\n" + friendlyReason;
        e.text += " - ";
        e.text += row.reason.empty() ? "unavailable" : row.reason;
    }
    return e;
}

std::optional<std::string> VersionPicker::selectedId(int index) const {
    if (index < 0 || index >= static_cast<int>(rows_.size())) return std::nullopt;
    if (!rows_[index].available) return std::nullopt;
    return rows_[index].id;
}

std::optional<std::string> VersionPicker::selectedIdForRow(std::string_view rowId) const {
    for (int i = 0; i < static_cast<int>(rows_.size()); ++i)
        if (rowIdFor(rows_[i].id) == rowId) return selectedId(i);
    return std::nullopt;
}

std::optional<int> VersionPicker::nextSelectable(int from, int direction) const {
    if (direction == 0) return std::nullopt;
    for (int i = from + direction; i >= 0 && i < static_cast<int>(rows_.size()); i += direction)
        if (rows_[i].available) return i;
    return std::nullopt;
}

} // namespace ui
