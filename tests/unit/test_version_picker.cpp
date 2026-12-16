#include <doctest.h>

#include <string>
#include <vector>

#include "ui/version_picker.hpp"

using ui::VersionPicker;
using ui::VersionRow;

namespace {

VersionRow row(std::string id, std::string label, bool available = true,
               std::string reason = {}) {
    return VersionRow{std::move(id), std::move(label), available, std::move(reason)};
}

} // namespace

TEST_CASE("m5 version picker returns the exact version id of a selectable row") {
    VersionPicker picker({row("original", "original - /media/film.mkv (local)"),
                          row("remux", "remux - http://host/film.mkv (http)")});
    REQUIRE(picker.rows().size() == 2);
    CHECK(picker.rowElement(0).id == VersionPicker::rowIdFor("original"));
    CHECK(picker.rowElement(0).id == VersionPicker::rowIdFor("original"));
    CHECK(picker.selectedIdForRow(VersionPicker::rowIdFor("remux")) ==
          std::optional<std::string>("remux"));
    CHECK(picker.rowElement(0).type == ui::ElementType::Button);
    CHECK(picker.rowElement(0).focusable);
    CHECK(picker.rowElement(0).text == "original - /media/film.mkv (local)");
    // The row's exact identity, not its position and not its label.
    CHECK(picker.selectedId(0) == std::optional<std::string>("original"));
    CHECK(picker.selectedId(1) == std::optional<std::string>("remux"));
    CHECK_FALSE(picker.selectedId(2).has_value());
    CHECK_FALSE(picker.selectedId(-1).has_value());
}

TEST_CASE("m5 version picker shows an unavailable version with its reason and never selects it") {
    VersionPicker picker({row("a", "a - /media/gone.mkv (local)", false, "source is unavailable"),
                          row("b", "b - /media/here.mkv (local)"),
                          row("c", "c - /media/also-gone.mkv (local)", false,
                              "source is unavailable")});
    const ui::Element unavailable = picker.rowElement(0);
    // Shown, with the saved model's reason, and out of the focus graph.
    CHECK(unavailable.type == ui::ElementType::Label);
    CHECK_FALSE(unavailable.focusable);
    CHECK(unavailable.text == "a - /media/gone.mkv (local) - source is unavailable");
    CHECK_FALSE(picker.selectedId(0).has_value());
    // Focus walks from the selectable row straight past the unavailable ones.
    CHECK_FALSE(picker.nextSelectable(1, 1).has_value());
    CHECK_FALSE(picker.nextSelectable(1, -1).has_value());
    CHECK(picker.selectedId(1) == std::optional<std::string>("b"));
}

TEST_CASE("m5 version picker nextSelectable skips unavailable rows") {
    VersionPicker picker({row("a", "a"), row("b", "b", false, "unavailable"), row("c", "c")});
    CHECK(picker.nextSelectable(0, 1) == std::optional<int>(2));
    CHECK(picker.nextSelectable(2, -1) == std::optional<int>(0));
    CHECK_FALSE(picker.nextSelectable(0, -1).has_value());
    CHECK_FALSE(picker.nextSelectable(2, 1).has_value());
    CHECK_FALSE(picker.nextSelectable(0, 0).has_value());
}

TEST_CASE("m5 version picker with no rows offers nothing to select") {
    VersionPicker picker({});
    CHECK(picker.rows().empty());
    CHECK_FALSE(picker.selectedId(0).has_value());
    CHECK_FALSE(picker.nextSelectable(-1, 1).has_value());
}
