#pragma once

#include <string>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"
#include "ui/text_entry.hpp"

namespace ui {

// Add-source route: the remote text grid (TextEntry) for one source URI plus
// Save/Cancel actions. The screen validates the URI itself and reports the
// reason inline; it never clears what was typed and never persists anything.
class AddSourceScreen {
public:
    struct Result {
        enum class Kind { None, Submit, Cancel };
        Kind kind = Kind::None;
        std::string uri; // set only on Submit
    };

    // initial: prefilled text (empty for a fresh add).
    explicit AddSourceScreen(std::string initial = {});

    const Element& root() const { return root_; }
    // The element the remote acts on: a TextEntry key while editing, an
    // action button once Down has left the grid's last row.
    const std::string& focusedId() const;

    Result handleKey(RemoteKey key, FrameTime now);
    // Committed text from a platform keyboard or debug API. Only while the
    // text grid is the active area; done moves focus to the action row.
    bool commitText(std::string_view text, bool done, std::string& error);
    // Result of an asynchronous submit owned by the caller (saving, refused,
    // session-only). Shown inline without clearing the typed value.
    void setStatus(const std::string& text);
    const std::string& status() const { return status_; }
    const std::string& draft() const { return entry_.value(); }

private:
    enum class Area { Grid, Actions };

    void rebuild();
    Result submit();

    TextEntry entry_;
    std::string status_;
    Area area_ = Area::Grid;
    Element root_;
    FocusGraph actionsGraph_;
    FocusController actionsFocus_;
};

} // namespace ui
