#include "ui/add_source_screen.hpp"

#include <cctype>
#include <string_view>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr std::string_view kSaveId = "add-source-save";
constexpr std::string_view kCancelId = "add-source-cancel";
constexpr std::string_view kHint = "https://… or /path/to/file.mkv";

std::string lowerAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Empty when `uri` may be added, else the reason shown inline. Owner ruling:
// a source is an Ether/plain HTTP(S) link or an absolute local file path.
std::string invalidReason(const std::string& uri) {
    if (uri.empty()) return "Enter a URL or file path";
    for (char c : uri)
        if (std::isspace(static_cast<unsigned char>(c)))
            return "A URL or path cannot contain spaces";
    const auto schemeEnd = uri.find("://");
    if (schemeEnd == std::string::npos) {
        if (uri.front() != '/') return "A file path must be absolute (start with /)";
        return {};
    }
    const std::string scheme = lowerAscii(std::string_view(uri).substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https")
        return "Only http:// and https:// links are supported";
    if (uri.size() <= schemeEnd + 3 || uri[schemeEnd + 3] == '/') return "The link has no host";
    return {};
}

Element actionButton(std::string_view id, std::string_view text) {
    Element e;
    e.type = ElementType::Button;
    e.id = std::string(id);
    e.text = std::string(text);
    e.focusable = true;
    e.style.centered = true;
    e.style.decoration = Decoration::Glass;
    e.style.radius = 28;
    e.style.background = Rgb{255, 255, 255};
    e.style.opacity = 36;
    e.style.width = AxisSize{172};
    e.style.height = AxisSize{56};
    e.style.text = theme::weightedStyle(TextRole::Control, FontWeight::SemiBold, 22);
    return e;
}

} // namespace

AddSourceScreen::AddSourceScreen(std::string initial) : entry_(std::move(initial)) {
    entry_.setHint(std::string(kHint));
    actionsGraph_.landingOrder = {std::string(kSaveId), std::string(kCancelId)};
    actionsGraph_.neighbors[std::string(kSaveId)].right = std::string(kCancelId);
    actionsGraph_.neighbors[std::string(kCancelId)].left = std::string(kSaveId);
    rebuild();
}

const std::string& AddSourceScreen::focusedId() const {
    return area_ == Area::Grid ? entry_.focusedId() : actionsFocus_.focusedId();
}

AddSourceScreen::Result AddSourceScreen::submit() {
    const std::string reason = invalidReason(entry_.value());
    if (!reason.empty()) {
        entry_.setError(reason); // inline; the typed value is kept
        rebuild();
        return {};
    }
    return Result{Result::Kind::Submit, entry_.value()};
}

AddSourceScreen::Result AddSourceScreen::handleKey(RemoteKey key, FrameTime now) {
    // Back leaves the screen from either area and never submits.
    if (key == RemoteKey::Back) return Result{Result::Kind::Cancel, {}};
    if (area_ == Area::Actions) {
        switch (key) {
            case RemoteKey::Left:
            case RemoteKey::Right:
                actionsFocus_.move(root_, actionsGraph_,
                                   key == RemoteKey::Left ? Direction::Left : Direction::Right);
                return {};
            case RemoteKey::Up:
                area_ = Area::Grid; // the grid keeps the key it had
                return {};
            case RemoteKey::Enter:
                return actionsFocus_.focusedId() == kSaveId ? submit()
                                                           : Result{Result::Kind::Cancel, {}};
            default:
                return {};
        }
    }
    switch (key) {
        case RemoteKey::Down: {
            const std::string before = entry_.focusedId();
            entry_.handleKey(key, now);
            if (entry_.focusedId() == before) area_ = Area::Actions; // past the last row
            rebuild();
            return {};
        }
        case RemoteKey::Enter: {
            // The grid's Enter edits; only its Done key finishes the entry.
            if (entry_.handleKey(key, now) == TextEntry::Result::Submitted) return submit();
            rebuild();
            return {};
        }
        case RemoteKey::Up:
        case RemoteKey::Left:
        case RemoteKey::Right:
            entry_.handleKey(key, now);
            rebuild();
            return {};
        default:
            return {};
    }
}

void AddSourceScreen::setStatus(const std::string& text) {
    if (status_ == text) return;
    status_ = text;
    if (Element* e = findElement(root_, "add-source-status")) e->text = status_;
}

void AddSourceScreen::rebuild() {
    root_ = Element{};
    root_.id = "add-source-root";
    root_.style.decoration = Decoration::Hero;
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{244, 154, 244, 0};
    root_.style.gap = 24;

    Element title;
    title.type = ElementType::Label;
    title.id = "add-source-title";
    title.text = "Add source";
    title.style.height = AxisSize{48};
    title.style.text = theme::roleStyle(TextRole::Heading, 48);
    root_.children.push_back(std::move(title));

    // The grid owns its own subtree and layout; embed it with its outer
    // padding cleared so it lines up with this screen's title.
    Element grid = entry_.root();
    grid.style.padding = Insets{};
    grid.style.height = AxisSize{412};
    if (auto* field = findElement(grid, "text-entry-value")) {
        field->style.height = AxisSize{76};
        field->style.decoration = Decoration::Glass;
        field->style.background = Rgb{30, 36, 48};
        field->style.radius = 32;
        field->style.borderColor = Rgb{195, 207, 228};
        field->style.borderAlpha = 98;
        field->style.borderWidth = 1;
        field->style.text = theme::weightedStyle(TextRole::Body, FontWeight::Medium, 30);
    }
    if (auto* hint = findElement(grid, "text-entry-hint")) {
        hint->style.text.color = theme::kTextSecondary;
        hint->displayText = "Enter a video link or local file path";
    }
    root_.children.push_back(std::move(grid));

    Element actions;
    actions.id = "add-source-actions";
    actions.style.flow = Flow::Row;
    actions.style.gap = 16;
    actions.style.height = AxisSize{56};
    actions.children.push_back(actionButton(kSaveId, "Save"));
    actions.children.push_back(actionButton(kCancelId, "Cancel"));
    root_.children.push_back(std::move(actions));

    Element status;
    status.type = ElementType::Label;
    status.id = "add-source-status";
    status.text = status_;
    status.style.height = AxisSize{32};
    root_.children.push_back(std::move(status));

    solveLayout(root_, LayoutConstraints{1920, 1080});
    actionsFocus_.reconcile(root_, actionsGraph_);
}

} // namespace ui
