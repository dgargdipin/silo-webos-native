#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// One stream a file carries, as the session's probe published it: `title` is
// the language's display name ("English", not "eng") and `detail` the codec and
// layout the probe actually read. Nothing here is re-derived from a header.
struct TrackRow {
    int streamIndex = -1;
    std::string title;
    std::string detail;
    bool supported = true;
    std::string refusalReason;
    bool commentary = false;
    bool forced = false;
    bool hearingImpaired = false;
    bool operator==(const TrackRow&) const = default;
};

// The rows one menu shows. activeIndex is the row the session reports as
// playing (a negative index means subtitles are off), pendingIndex the row a
// switch was asked for and not yet confirmed; both index `rows`.
struct TrackMenuModel {
    enum class Kind { Audio, Subtitle };
    Kind kind = Kind::Audio;
    std::vector<TrackRow> rows;
    int activeIndex = -1;
    int pendingIndex = -1;
    bool operator==(const TrackMenuModel&) const = default;
};

// What the viewer chose. streamIndex is the chosen stream for Audio and
// Subtitle and -1 for every other kind.
struct TrackMenuResult {
    enum class Kind { None, Audio, Subtitle, SubtitlesOff, SubtitleSettings, Back };
    Kind kind = Kind::None;
    int streamIndex = -1;
};

// Detail line for an audio row: the codec always, then the layout the probe
// read, or - when only a count is known - that count ("6 channels"). A layout
// name is never guessed from a count, so nothing claims "5.1" the file does not
// carry.
std::string audioTrackDetail(std::string_view codec, std::string_view layout, int channels);

// Track chooser overlay for the player: the audio streams the file carries, or
// its subtitle streams plus an always-present Off row. It owns no playback and
// switches nothing: Enter reports the chosen stream and the caller carries it
// through the ordinary session path.
//
// Retained: rows, their ids and the element tree live across openings, so
// opening and closing a warmed menu allocates nothing. The tree is rebuilt only
// when the drawn rows change; a selection update alone moves neither focus nor
// the scroll window, whichever rows moved.
class TrackMenu {
public:
    // Rows laid out at once; a longer list scrolls with focus.
    static constexpr int kVisibleRows = 6;
    // Marks making a row's state readable. The bitmap font is ASCII only, so
    // the marks are text and not glyphs.
    static constexpr std::string_view kActiveMarker = "* ";
    static constexpr std::string_view kPendingMarker = " (pending)";
    static constexpr std::string_view kOffLabel = "Off";
    static constexpr std::string_view kSettingsLabel = "Subtitle settings";
    // Shown for a refused row whose model carries no reason of its own.
    static constexpr std::string_view kUnavailableLabel = "Unavailable";

    TrackMenu() = default;

    // The rows to draw. A model equal to the one already drawn is not a change:
    // focus and the scroll window stay exactly where the viewer left them.
    void update(const TrackMenuModel& model);
    // Opens on the row the session reports as active (the first choosable row
    // when it reports none), never on a row an earlier visit left focused.
    void open();

    const Element& root() const { return root_; }
    const std::string& focusedId() const { return focus_.focusedId(); }
    // Row holding focus, -1 when the menu has no choosable row.
    int focusedRow() const;
    // First laid-out row, so a caller can assert the scrolling window.
    int windowStart() const { return windowStart_; }
    const TrackMenuModel& model() const { return model_; }
    FocusPose pose(std::string_view id, FrameTime now) const { return animator_.pose(id, now); }

    // Up/Down move focus and scroll the window; Enter reports the focused row;
    // Back leaves the menu without choosing. Left/Right are not this overlay's
    // business.
    TrackMenuResult handleKey(RemoteKey key, FrameTime now);

private:
    struct Entry {
        std::string text;
        bool choosable = false;
        TrackMenuResult choice;
    };

    int activeRow() const;
    int firstChoosableRow() const;
    int nextChoosableRow(int from, int step) const;
    // Entries and ids for model_; the element tree waits for the next build.
    void apply();
    // Moves focus to `row`, rebuilding only when `row` leaves the drawn window.
    void showRow(int row);
    void build(int focusRow);

    TrackMenuModel model_;
    std::vector<Entry> entries_;
    std::vector<std::string> rowIds_;
    Element root_;
    FocusGraph graph_;
    FocusController focus_;
    FocusAnimator animator_;
    int windowStart_ = 0;
    // Window the element tree was last built for, -1 before the first build.
    int builtStart_ = -1;
    bool dirty_ = true;
};

} // namespace ui
