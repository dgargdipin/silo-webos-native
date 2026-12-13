#include "ui/sources_screen.hpp"

#include <algorithm>
#include <string_view>

#include "ui/layout.hpp"

namespace ui {
namespace {

constexpr int kRowHeight = 72;
constexpr int kRowGap = 8;
// The add row sits above the scrolling window, so the list is one row taller
// than the number of visible source rows.
constexpr int kListHeight = kRowHeight + kRowGap +
    SourcesScreen::kVisibleRows * kRowHeight + (SourcesScreen::kVisibleRows - 1) * kRowGap;
constexpr std::string_view kRowPrefix = "source-";

Element label(std::string id, std::string text, int height) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{height};
    return e;
}

std::string rowId(int index) { return std::string(kRowPrefix) + std::to_string(index); }

// Local stand-in for the shared media::redactUri helper (T9 lane); switch to
// that helper once it lands. Credentials and query/fragment are dropped so a
// signed URL never reaches element text or /state.
std::string redactForDisplay(const std::string& uri) {
    std::string out = uri;
    const auto schemeEnd = out.find("://");
    if (schemeEnd != std::string::npos) {
        const auto authorityStart = schemeEnd + 3;
        const auto authorityEnd = out.find_first_of("/?#", authorityStart);
        const auto at = out.rfind('@', authorityEnd);
        if (at != std::string::npos && at >= authorityStart)
            out.erase(authorityStart, at + 1 - authorityStart);
    }
    const auto params = out.find_first_of("?#");
    if (params != std::string::npos) {
        out.erase(params);
        out += " (parameters redacted)";
    }
    return out;
}

std::string sourceLabel(const media::MediaSource& source) {
    std::string out = redactForDisplay(source.uri);
    if (!source.available) out += " - unavailable";
    return out;
}

// Focus for `preferred`: the nearest available row at or after it, else the
// first available one. Unavailable rows are never focusable.
int availableRow(const std::vector<media::MediaSource>& sources, int preferred) {
    for (int i = std::max(preferred, 0); i < (int)sources.size(); ++i)
        if (sources[i].available) return i;
    for (int i = 0; i < (int)sources.size(); ++i)
        if (sources[i].available) return i;
    return -1;
}

// Next available row in the `delta` direction; -1 at the list edges.
int stepRow(const std::vector<media::MediaSource>& sources, int from, int delta) {
    for (int i = from + delta; i >= 0 && i < (int)sources.size(); i += delta)
        if (sources[i].available) return i;
    return -1;
}

// Window start that keeps `index` inside kVisibleRows, clamped to the list.
int windowFor(int start, int index, int count) {
    if (index < 0) return 0;
    if (index < start) start = index;
    if (index >= start + SourcesScreen::kVisibleRows) start = index - SourcesScreen::kVisibleRows + 1;
    return std::clamp(start, 0, std::max(0, count - SourcesScreen::kVisibleRows));
}

} // namespace

SourcesScreen::SourcesScreen(media::SourcesModel& model, FrameTime now) : model_(model) {
    (void)now;
    build(availableRow(model_.sources(), model_.selectedIndex()));
    animator_.reset(focus_.focusedId());
}

void SourcesScreen::build(int focusIndex) {
    const auto& sources = model_.sources();
    const int count = (int)sources.size();
    windowStart_ = windowFor(windowStart_, focusIndex, count);

    root_ = Element{};
    root_.id = "sources-root";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, 88, 88, 0};
    root_.style.gap = 24;
    root_.children.push_back(label("sources-title", "Sources", 48));

    Element list;
    list.id = "sources-list";
    list.style.flow = Flow::Column;
    list.style.gap = kRowGap;
    list.style.height = AxisSize{kListHeight}; // rows scroll under a fixed window

    graph_ = FocusGraph{};
    {
        Element add;
        add.type = ElementType::Button;
        add.id = std::string(kAddRowId);
        add.text = "+ Add source";
        add.focusable = true;
        add.style.height = AxisSize{kRowHeight};
        list.children.push_back(std::move(add));
        graph_.landingOrder.push_back(std::string(kAddRowId));
    }
    const int end = std::min(count, windowStart_ + kVisibleRows);
    for (int i = windowStart_; i < end; ++i) {
        const std::string id = rowId(i);
        Element row;
        row.type = ElementType::Button;
        row.id = id;
        row.text = sourceLabel(sources[i]);
        row.focusable = sources[i].available;
        row.style.height = AxisSize{kRowHeight};
        list.children.push_back(std::move(row));
        if (sources[i].available) graph_.landingOrder.push_back(id);
    }
    if (sources.empty()) {
        Element empty;
        empty.type = ElementType::Label;
        empty.id = "sources-empty";
        empty.text = "No sources. Add a file or URL.";
        empty.style.height = AxisSize{48};
        list.children.push_back(std::move(empty));
    }
    root_.children.push_back(std::move(list));
    root_.children.push_back(label("sources-status", status_, 32));
    solveLayout(root_, LayoutConstraints{1920, 1080});

    if (focusIndex >= 0) {
        focus_.restore(root_, graph_, rowId(focusIndex));
        const int focused = focusedIndex();
        if (focused >= 0) model_.select(focused); // selection mirrors focus
    } else {
        focus_.reconcile(root_, graph_);
    }
}

void SourcesScreen::setStatus(const std::string& text) {
    status_ = text;
    if (Element* e = findElement(root_, "sources-status")) e->text = status_;
}

int SourcesScreen::focusedIndex() const {
    const std::string& id = focus_.focusedId();
    if (id.rfind(kRowPrefix, 0) != 0) return -1;
    try {
        return std::stoi(id.substr(kRowPrefix.size()));
    } catch (const std::exception&) {
        return -1;
    }
}

void SourcesScreen::refresh(FrameTime now) {
    (void)now;
    const auto& sources = model_.sources();
    const int keep = focusedIndex() >= 0 ? focusedIndex() : model_.selectedIndex();
    build(availableRow(sources, keep));
    animator_.reset(focus_.focusedId());
}

SourcesScreen::Action SourcesScreen::handleKey(RemoteKey key, FrameTime now) {
    switch (key) {
        case RemoteKey::Up:
        case RemoteKey::Down: {
            if (focus_.focusedId() == kAddRowId) {
                // Down leaves the add row for the first openable source.
                const int first = availableRow(model_.sources(), 0);
                if (key == RemoteKey::Down && first >= 0) {
                    build(first);
                    animator_.retarget(focus_.focusedId(), now);
                }
                return Action::None; // Up clamps on the add row
            }
            const int next = stepRow(model_.sources(), focusedIndex(),
                                     key == RemoteKey::Up ? -1 : 1);
            if (next < 0) {
                if (key == RemoteKey::Up) { // Up from the first source: add row
                    build(availableRow(model_.sources(), model_.selectedIndex()));
                    focus_.restore(root_, graph_, std::string(kAddRowId));
                    animator_.retarget(focus_.focusedId(), now);
                }
                return Action::None;
            }
            build(next);
            animator_.retarget(focus_.focusedId(), now);
            return Action::None;
        }
        case RemoteKey::Enter: {
            if (focus_.focusedId() == kAddRowId) return Action::AddSource;
            const auto& sources = model_.sources();
            const int index = focusedIndex();
            if (index < 0 || index >= (int)sources.size() || !sources[index].available)
                return Action::None; // unavailable sources never open
            model_.select(index);
            return Action::OpenSelected;
        }
        case RemoteKey::Back:
            return Action::Back;
        default:
            return Action::None;
    }
}

} // namespace ui
