#pragma once

#include <string>

#include "ether/session.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/text_entry.hpp"

namespace ui {

// Ether connection settings route: the server base URL (docs/ether/api.md §1)
// and the bearer token, entered with the remote over the TextEntry grid. It
// validates with ether::checkSettings() before a Submit, reports the exact
// reason inline, and never clears what was typed. It persists nothing, opens
// no socket and never renders or logs the token in clear.
//
// Element ids: "ether-settings-url" / "ether-settings-token" (focusable field
// rows) with "-label" and "-value" children, "ether-settings-error" (inline
// reason, empty when none), "ether-settings-save" and "ether-settings-cancel".
// While editing, the field's TextEntry grid is embedded and owns the keys.
class EtherSettingsScreen {
public:
    struct Result {
        enum class Kind { None, Submit, Cancel };
        Kind kind = Kind::None;
        // Set only on Submit, with the values exactly as the owner typed them.
        ether::EtherSettings settings;
    };

    // initial: prefilled settings (default for a first setup). The token is
    // masked, never shown in clear.
    explicit EtherSettingsScreen(ether::EtherSettings initial = {});

    const Element& root() const { return root_; }
    const std::string& focusedId() const;
    // One line for the status bar, e.g. "Ether https://host:8090 (not
    // connected)"; built from redacted values, so it never holds the token.
    std::string description() const;

    Result handleKey(RemoteKey key, FrameTime now);

private:
    enum class Area { Fields, Actions, Editing };

    const TextEntry& activeEntry() const { return editingToken_ ? token_ : url_; }
    ether::EtherSettings current() const;
    std::string shownValue(const TextEntry& entry, bool editing) const;
    Result submit();
    void rebuild();

    TextEntry url_;
    TextEntry token_;
    Area area_ = Area::Fields;
    bool editingToken_ = false; // which entry the embedded grid edits
    std::string error_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
};

} // namespace ui
