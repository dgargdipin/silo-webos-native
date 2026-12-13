#pragma once

#include <string>

#include "media/sources_model.hpp"
#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// First production-shaped M3 screen: the registered sources as a focusable
// list. It owns no playback; the caller acts on OpenSelected.
class SourcesScreen {
public:
    enum class Action { None, OpenSelected, Back };

    explicit SourcesScreen(media::SourcesModel& model, FrameTime now);

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    // Rebuild rows after the model changes (keeps focus when possible).
    void refresh(FrameTime now);

    Action handleKey(RemoteKey key, FrameTime now);

private:
    void build();
    int focusedIndex() const;

    media::SourcesModel& model_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
};

} // namespace ui
