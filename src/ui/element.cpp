#include "ui/element.hpp"

#include <unordered_set>

namespace ui {

std::string_view elementTypeName(ElementType type) {
    switch (type) {
        case ElementType::Container: return "container";
        case ElementType::Label: return "label";
        case ElementType::Button: return "button";
    }
    return "unknown";
}

bool validateElementIds(const Element& root) {
    std::unordered_set<std::string_view> seen;
    bool ok = true;
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (e.id.empty() || !seen.insert(e.id).second) ok = false;
    });
    return ok;
}

Element* findElement(Element& root, std::string_view id) {
    Element* found = nullptr;
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (!found && e.id == id) found = const_cast<Element*>(&e);
    });
    return found;
}

const Element* findElement(const Element& root, std::string_view id) {
    const Element* found = nullptr;
    visitPreorder(root, [&](const Element& e, const Element*) {
        if (!found && e.id == id) found = &e;
    });
    return found;
}

void visitPreorder(const Element& root,
                   const std::function<void(const Element&, const Element*)>& visit) {
    const std::function<void(const Element&, const Element*)> walk =
        [&](const Element& e, const Element* parent) {
            visit(e, parent);
            for (const Element& child : e.children) walk(child, &e);
        };
    walk(root, nullptr);
}

} // namespace ui
