#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ui/element.hpp"

namespace ui {

// One saved version of an item, as the saved model describes it. `id` is the
// exact version identity the caller plays; `label` is what distinguishes it
// (the saved delivery path and type). A version the saved model reports as
// unavailable keeps its reason and is never selectable.
struct VersionRow {
    std::string id;
    std::string label;
    bool available = false;
    std::string reason; // why it cannot start; empty when available
};

// The version list on a Detail screen. It builds one row per saved version:
// an available row is a focusable button, an unavailable row is a label that
// carries its reason, so the remote can never start it.
class VersionPicker {
public:
    static constexpr std::string_view kRowPrefix = "version-row-";

    static std::string rowId(int index) { return std::string(kRowPrefix) + std::to_string(index); }

    explicit VersionPicker(std::vector<VersionRow> rows) : rows_(std::move(rows)) {}

    const std::vector<VersionRow>& rows() const { return rows_; }

    // The row's element, placed in the tree by the caller.
    Element rowElement(int index) const;
    // Exact version id of a selectable row; nullopt for an unavailable row or
    // an index outside the list.
    std::optional<std::string> selectedId(int index) const;

    // Where the next version row lives, skipping unavailable rows: the
    // viewer's focus never lands on a version that cannot start.
    std::optional<int> nextSelectable(int from, int direction) const;

private:
    std::vector<VersionRow> rows_;
};

} // namespace ui
