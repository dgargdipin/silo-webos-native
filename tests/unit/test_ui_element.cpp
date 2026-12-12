#include <doctest.h>

#include <string>
#include <vector>

#include "ui/element.hpp"

namespace {

ui::Element makeElement(ui::ElementType type, std::string id) {
    ui::Element e;
    e.type = type;
    e.id = std::move(id);
    return e;
}

} // namespace

TEST_CASE("m2 tree preserves identity and parent order") {
    ui::Element root = makeElement(ui::ElementType::Container, "root");
    ui::Element row = makeElement(ui::ElementType::Container, "row");
    row.children.push_back(makeElement(ui::ElementType::Button, "a"));
    row.children.push_back(makeElement(ui::ElementType::Button, "b"));
    root.children.push_back(std::move(row));
    root.children.push_back(makeElement(ui::ElementType::Label, "label"));

    // Preorder traversal with parent links (root has none).
    std::vector<std::string> order;
    std::vector<std::string> parents;
    ui::visitPreorder(root, [&](const ui::Element& e, const ui::Element* parent) {
        order.push_back(e.id);
        parents.push_back(parent ? parent->id : "<null>");
    });
    CHECK(order == std::vector<std::string>{"root", "row", "a", "b", "label"});
    CHECK(parents == std::vector<std::string>{"<null>", "root", "row", "row", "root"});

    // Type names are the lowercase wire names used by /state.
    CHECK(ui::elementTypeName(ui::ElementType::Container) == "container");
    CHECK(ui::elementTypeName(ui::ElementType::Label) == "label");
    CHECK(ui::elementTypeName(ui::ElementType::Button) == "button");

    // Lookup: mutable and const overloads agree; missing returns null.
    ui::Element* b = ui::findElement(root, "b");
    REQUIRE(b != nullptr);
    b->text = "changed";
    const ui::Element& constRoot = root;
    const ui::Element* constB = ui::findElement(constRoot, "b");
    REQUIRE(constB != nullptr);
    CHECK(constB->text == "changed");
    CHECK(ui::findElement(root, "missing") == nullptr);

    // Stable IDs are required: empty IDs and duplicates are rejected.
    CHECK(ui::validateElementIds(root));
    ui::Element emptyId = root;
    emptyId.children[1].id = "";
    CHECK_FALSE(ui::validateElementIds(emptyId));
    ui::Element duplicate = root;
    duplicate.children[1].id = "a"; // same id in a separate branch
    CHECK_FALSE(ui::validateElementIds(duplicate));
}
