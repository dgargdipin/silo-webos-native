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
    // Keep individual release names for disambiguation inside a group.
    // The group itself needs only the quality, option count and action.
    if (row.available) {
        const auto best = row.label.find("\nBest: ");
        if (best != std::string::npos) e.displayText = row.label.substr(0, best);
        if (row.label.starts_with("Auto · ")) e.displayText = "Automatic  ·  Best available quality";
        if (row.label.starts_with("Find all versions · ")) e.displayText = "Browse all versions";
    }
    e.style.height = AxisSize{kRowHeight};
    e.style.radius = 16;
    e.style.decoration = Decoration::Glass;
    e.style.focusStyle = FocusStyle::LuminousGlass;
    e.style.opacity = row.available ? 0 : 175;
    e.style.borderColor = Rgb{255, 255, 255};
    e.style.borderAlpha = row.available ? 30 : 18;
    e.style.borderWidth = 1;
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 21, true, 2);
    if (row.available) {
        e.type = ElementType::Button;
        e.focusable = true;
        e.style.background = Rgb{22, 26, 36};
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
        e.style.background = theme::refusedRow();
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
