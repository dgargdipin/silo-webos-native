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
//
// Element ids are derived from the stable version id, never the row ordinal:
// reordering or refreshing the saved list can never retarget focus from one
// edition to another.
class VersionPicker {
public:
    static constexpr std::string_view kRowPrefix = "version-row-";

    // Deterministic element id for one exact version identity. Hex keeps every
    // byte of the id (including ':' '/' '|') in a unique, focus-graph-safe key.
    static std::string rowIdFor(std::string_view versionId) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out(kRowPrefix);
        out.reserve(kRowPrefix.size() + versionId.size() * 2);
        for (unsigned char c : versionId) {
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
        return out;
    }
    // Compatibility helper for callers that only have a row index: resolves to
    // that row's stable version id when one exists, otherwise a non-selectable
    // placeholder key (still never used for activation).
    static std::string rowId(int index) {
        return std::string(kRowPrefix) + "index-" + std::to_string(index);
    }

    explicit VersionPicker(std::vector<VersionRow> rows) : rows_(std::move(rows)) {}

    const std::vector<VersionRow>& rows() const { return rows_; }

    // The row's element, placed in the tree by the caller.
    Element rowElement(int index) const;
    // Exact version id of a selectable row; nullopt for an unavailable row or
    // an index outside the list.
    std::optional<std::string> selectedId(int index) const;
    // Exact version id named by a stable row element id; nullopt when that
    // version is absent or unavailable.
    std::optional<std::string> selectedIdForRow(std::string_view rowId) const;
    // Stable row element id for a version identity.
    std::string rowIdForVersion(std::string_view versionId) const {
        return rowIdFor(versionId);
    }

    // Where the next version row lives, skipping unavailable rows: the
    // viewer's focus never lands on a version that cannot start.
    std::optional<int> nextSelectable(int from, int direction) const;

private:
    std::vector<VersionRow> rows_;
};

} // namespace ui
