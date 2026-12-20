#include "ui/version_picker.hpp"

#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 56;

std::string tailPreservingVersionLabel(std::string_view label, std::size_t maxChars = 160) {
    if (label.size() <= maxChars) return std::string(label);
    // Keep the resolution/codec prefix AND the distinguishing release suffix
    // (e.g. "Original.mkv" vs "Redub.mkv", fixing F104).
    const std::size_t suffix = std::min<std::size_t>(28, maxChars / 3);
    const std::size_t prefix = maxChars - suffix - 3;
    return std::string(label.substr(0, prefix)) + "..." +
           std::string(label.substr(label.size() - suffix));
}

} // namespace

Element VersionPicker::rowElement(int index) const {
    const VersionRow& row = rows_[index];
    Element e;
    e.id = rowIdFor(row.id);
    e.text = tailPreservingVersionLabel(row.label, 160);
    e.style.height = AxisSize{kRowHeight};
    e.style.radius = 14;
    e.style.opacity = row.available ? 215 : 185;
    e.style.borderColor = Rgb{255, 255, 255};
    e.style.borderAlpha = row.available ? 28 : 16;
    e.style.borderWidth = 1;
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::Medium, 21);
    if (row.available) {
        e.type = ElementType::Button;
        e.focusable = true;
        e.style.background = Rgb{24, 27, 36};
        e.style.icon = IconKind::Versions;
        e.style.iconSize = 20;
    } else if (row.reason == "loading" || row.reason == "ether_catalogue_no_versions") {
        // Loading and empty-container states are informational, never red errors.
        e.type = ElementType::Label;
        e.style.background = Rgb{22, 26, 36};
        e.style.opacity = 195;
        e.style.borderAlpha = 22;
        e.style.text.color =
            row.reason == "loading" ? Rgb{188, 196, 214} : Rgb{166, 174, 190};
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
