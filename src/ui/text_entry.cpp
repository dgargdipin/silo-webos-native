#include "ui/text_entry.hpp"

#include <algorithm>
#include <vector>

#include "ui/layout.hpp"
#include "ui/theme.hpp"

namespace ui {
namespace {

constexpr std::string_view kKeyPrefix = "text-entry-key-";
constexpr std::string_view kKeyLeft = "text-entry-key-left";
constexpr std::string_view kKeyRight = "text-entry-key-right";
constexpr std::string_view kKeyBackspace = "text-entry-key-backspace";
constexpr std::string_view kKeyDelete = "text-entry-key-delete";
constexpr std::string_view kKeyClear = "text-entry-key-clear";
constexpr std::string_view kKeyShift = "text-entry-key-shift";
constexpr std::string_view kKeySymbols = "text-entry-key-symbols";
constexpr std::string_view kKeyDone = "text-entry-key-done";

struct ActionKey {
    std::string_view id;
    std::string_view label;
};

constexpr ActionKey kActionKeys[] = {
    {kKeyLeft, "<"},      {kKeyRight, ">"},     {kKeyBackspace, "Bksp"}, {kKeyDelete, "Del"},
    {kKeyClear, "Clear"}, {kKeyShift, "Shift"}, {kKeySymbols, "Sym"},    {kKeyDone, "Done"},
};

// Printable ASCII, split into key layers whose union is 0x20..0x7E. A signed
// URL must survive entry byte-for-byte, so no punctuation is missing and Sym
// cycles Symbols -> Symbols2 rather than dropping marks.
std::string_view layerCharacters(TextEntry::Layer layer) {
    switch (layer) {
        case TextEntry::Layer::Lower:
            return "abcdefghijklmnopqrstuvwxyz";
        case TextEntry::Layer::Upper:
            return "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        case TextEntry::Layer::Symbols:
            return "0123456789:/?&=.%_-+#@[]~";
        case TextEntry::Layer::Symbols2:
            return " !\"$'()*,;<>\\^`{|}";
    }
    return {};
}

std::string keyId(char c) { return std::string(kKeyPrefix) + c; }

std::string_view keyLabel(std::string_view id) {
    if (id.size() == kKeyPrefix.size() + 1 && id.substr(0, kKeyPrefix.size()) == kKeyPrefix) {
        const std::string_view c = id.substr(kKeyPrefix.size());
        return c == " " ? std::string_view("Space") : c; // visible label for the blank key
    }
    for (const ActionKey& key : kActionKeys)
        if (key.id == id) return key.label;
    return {};
}

// Printable, well-formed UTF-8 only: a buffer the painter hands to shaping
// must never hold a lone continuation byte, an overlong/surrogate sequence or
// a control character.
bool validUtf8(std::string_view text) {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        int len = 0;
        char32_t cp = 0;
        if (c < 0x80) {
            len = 1;
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && c >= 0xC2) {
            len = 2;
            cp = c & 0x1Fu;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0Fu;
        } else if ((c & 0xF8) == 0xF0 && c <= 0xF4) {
            len = 4;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if (i + static_cast<std::size_t>(len) > text.size()) return false;
        for (int k = 1; k < len; ++k) {
            const auto cc = static_cast<unsigned char>(text[i + static_cast<std::size_t>(k)]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
            (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        // C0, DEL and C1 controls are not printable text.
        if (cp < 0x20 || (cp >= 0x7F && cp <= 0x9F)) return false;
        i += static_cast<std::size_t>(len);
    }
    return true;
}

std::size_t prevBoundary(const std::string& text, std::size_t pos) {
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) --pos;
    return pos;
}

std::size_t nextBoundary(const std::string& text, std::size_t pos) {
    if (pos >= text.size()) return text.size();
    ++pos;
    while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) ++pos;
    return pos;
}

Element line(std::string id, std::string text) {
    Element e;
    e.type = ElementType::Label;
    e.id = std::move(id);
    e.text = std::move(text);
    e.style.height = AxisSize{32};
    e.style.text = theme::roleStyle(TextRole::Body, 24);
    return e;
}

} // namespace

TextEntry::TextEntry(std::string initial) {
    if (validUtf8(initial) && initial.size() <= kMaxLength) {
        initial_ = initial;
        value_ = std::move(initial);
    }
    cursor_ = value_.size();
    rebuild();
}

std::string TextEntry::labelText() const {
    std::string out;
    out.reserve(value_.size() + 1);
    std::size_t i = 0;
    while (true) {
        if (i == cursor_) out += kCaretMark;
        if (i >= value_.size()) break;
        const std::size_t next = nextBoundary(value_, i);
        if (masked_) out += '*'; // length and caret only, never the value
        else out.append(value_, i, next - i);
        i = next;
    }
    return out;
}

std::optional<std::string> TextEntry::takeSubmission() {
    std::optional<std::string> out;
    out.swap(submission_);
    return out;
}

void TextEntry::setHint(std::string text) {
    hint_ = std::move(text);
    rebuild();
}

void TextEntry::setError(std::string text) {
    error_ = std::move(text);
    rebuild();
}

void TextEntry::setMasked(bool masked) {
    masked_ = masked;
    rebuild();
}

void TextEntry::setLayer(Layer layer) {
    layer_ = layer;
    rebuild();
}

bool TextEntry::insertChar(char c) {
    if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) return false;
    if (value_.size() >= kMaxLength) return false; // refuse at the bound, never truncate
    value_.insert(cursor_, 1, c);
    ++cursor_;
    recordEdit();
    rebuild();
    return true;
}

bool TextEntry::commitUtf8(std::string_view text, std::string& error) {
    if (!validUtf8(text)) {
        error = "Committed text is not valid printable UTF-8";
        setError(error);
        return false;
    }
    if (text.size() > kMaxLength || value_.size() + text.size() > kMaxLength) {
        error = "Committed text is too long";
        setError(error);
        return false;
    }
    if (!text.empty()) {
        value_.insert(cursor_, text);
        cursor_ += text.size();
        recordEdit();
        rebuild();
    }
    error.clear();
    return true;
}

bool TextEntry::eraseBackward() {
    if (cursor_ == 0) return false;
    const std::size_t start = prevBoundary(value_, cursor_);
    value_.erase(start, cursor_ - start);
    cursor_ = start;
    recordEdit();
    rebuild();
    return true;
}

bool TextEntry::eraseForward() {
    if (cursor_ >= value_.size()) return false;
    const std::size_t end = nextBoundary(value_, cursor_);
    value_.erase(cursor_, end - cursor_);
    recordEdit();
    rebuild();
    return true;
}

bool TextEntry::caretLeft() {
    if (cursor_ == 0) return false;
    cursor_ = prevBoundary(value_, cursor_);
    rebuild();
    return true;
}

bool TextEntry::caretRight() {
    if (cursor_ >= value_.size()) return false;
    cursor_ = nextBoundary(value_, cursor_);
    rebuild();
    return true;
}

void TextEntry::recordEdit() {
    error_.clear();
    submission_.reset();
}

void TextEntry::shiftCase() { setLayer(layer_ == Layer::Lower ? Layer::Upper : Layer::Lower); }

void TextEntry::toggleSymbols() {
    if (layer_ == Layer::Symbols) setLayer(Layer::Symbols2);
    else if (layer_ == Layer::Symbols2) setLayer(Layer::Lower);
    else setLayer(Layer::Symbols);
}

TextEntry::Result TextEntry::handleKey(RemoteKey key, FrameTime now) {
    (void)now; // no easing yet; the signature is fixed for the screen contract
    switch (key) {
        case RemoteKey::Left:
            focus_.move(root_, graph_, Direction::Left);
            return Result::None;
        case RemoteKey::Right:
            focus_.move(root_, graph_, Direction::Right);
            return Result::None;
        case RemoteKey::Up:
            focus_.move(root_, graph_, Direction::Up);
            return Result::None;
        case RemoteKey::Down:
            focus_.move(root_, graph_, Direction::Down);
            return Result::None;
        case RemoteKey::Enter:
            return activate(focus_.focusedId());
        case RemoteKey::Back:
            // Cancel discards the edit and restores the value we started with.
            value_ = initial_;
            cursor_ = value_.size();
            layer_ = Layer::Lower;
            error_.clear();
            submission_.reset();
            rebuild();
            return Result::Cancelled;
        case RemoteKey::LongPress:
            return Result::None;
    }
    return Result::None;
}

TextEntry::Result TextEntry::activate(std::string_view keyId) {
    if (keyId.size() == kKeyPrefix.size() + 1 && keyId.substr(0, kKeyPrefix.size()) == kKeyPrefix) {
        if (!insertChar(keyId.back()))
            error_ = "Input limit reached (" + std::to_string(kMaxLength) + " characters)";
        return Result::None;
    }
    if (keyId == kKeyLeft) {
        caretLeft();
    } else if (keyId == kKeyRight) {
        caretRight();
    } else if (keyId == kKeyBackspace) {
        eraseBackward();
    } else if (keyId == kKeyDelete) {
        eraseForward();
    } else if (keyId == kKeyClear) {
        value_.clear();
        cursor_ = 0;
        recordEdit();
        rebuild();
    } else if (keyId == kKeyShift) {
        shiftCase();
    } else if (keyId == kKeySymbols) {
        toggleSymbols();
    } else if (keyId == kKeyDone) {
        submission_ = value_;
        return Result::Submitted;
    }
    return Result::None;
}

void TextEntry::rebuild() {
    root_ = Element{};
    root_.id = "text-entry";
    root_.style.flow = Flow::Column;
    root_.style.padding = Insets{88, 88, 88, 0};
    root_.style.gap = 24;

    Element value;
    value.type = ElementType::Label;
    value.id = "text-entry-value";
    value.text = labelText();
    value.style.height = AxisSize{56};
    value.style.text = theme::roleStyle(TextRole::Heading, 40);
    root_.children.push_back(std::move(value));

    if (!hint_.empty()) root_.children.push_back(line("text-entry-hint", hint_));
    if (!error_.empty()) root_.children.push_back(line("text-entry-error", error_));

    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    for (char c : layerCharacters(layer_)) {
        row.push_back(keyId(c));
        if (static_cast<int>(row.size()) == kColumns) {
            rows.push_back(row);
            row.clear();
        }
    }
    if (!row.empty()) rows.push_back(row);
    row.clear();
    for (const ActionKey& key : kActionKeys) row.emplace_back(key.id);
    rows.push_back(row);

    Element keys;
    keys.id = "text-entry-keys";
    keys.style.flow = Flow::Column;
    keys.style.gap = 8;
    keys.style.height =
        AxisSize{static_cast<int>(rows.size()) * 56 + (static_cast<int>(rows.size()) - 1) * 8};

    graph_ = FocusGraph{};
    for (std::size_t r = 0; r < rows.size(); ++r) {
        Element rowElement;
        rowElement.id = "text-entry-row-" + std::to_string(r);
        rowElement.style.flow = Flow::Row;
        rowElement.style.gap = 8;
        for (std::size_t c = 0; c < rows[r].size(); ++c) {
            Element key;
            key.type = ElementType::Button;
            key.id = rows[r][c];
            key.text = std::string(keyLabel(key.id));
            key.focusable = true;
            key.style.width = AxisSize{96};
            key.style.centered = true;
            key.style.decoration = Decoration::Glass;
            key.style.radius = 20;
            key.style.background = Rgb{255, 255, 255};
            key.style.opacity = 36;
            key.style.height = AxisSize{56};
            key.style.text = theme::roleStyle(TextRole::Control, 22);
            rowElement.children.push_back(std::move(key));

            graph_.landingOrder.push_back(rows[r][c]);
            Neighbors neighbors;
            if (c > 0) neighbors.left = rows[r][c - 1];
            if (c + 1 < rows[r].size()) neighbors.right = rows[r][c + 1];
            // Ragged rows clamp the column, so no arrow key is ever a dead end.
            if (r > 0) neighbors.up = rows[r - 1][std::min(c, rows[r - 1].size() - 1)];
            if (r + 1 < rows.size())
                neighbors.down = rows[r + 1][std::min(c, rows[r + 1].size() - 1)];
            graph_.neighbors[rows[r][c]] = std::move(neighbors);
        }
        keys.children.push_back(std::move(rowElement));
    }
    root_.children.push_back(std::move(keys));

    solveLayout(root_, LayoutConstraints{1920, 1080});
    focus_.reconcile(root_, graph_);
}

} // namespace ui
