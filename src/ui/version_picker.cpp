#include "ui/version_picker.hpp"

#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 56;

} // namespace

Element VersionPicker::rowElement(int index) const {
    const VersionRow& row = rows_[index];
    Element e;
    e.id = rowIdFor(row.id);
    e.text = row.label;
    e.style.height = AxisSize{kRowHeight};
    e.style.text = theme::roleStyle(TextRole::Control, 24);
    if (row.available) {
        e.type = ElementType::Button;
        e.focusable = true;
    } else {
        // A version that cannot start keeps its reason on screen and out of
        // the focus graph, so Enter can never reach it.
        e.type = ElementType::Label;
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
