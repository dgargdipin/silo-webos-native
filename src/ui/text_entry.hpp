#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "ui/element.hpp"
#include "ui/focus.hpp"
#include "ui/input.hpp"

namespace ui {

// Remote-only text editor: a D-pad keyboard grid plus the edited line.
// Pure logic — it builds the paint model (Element tree + labelText()) but
// does no rendering. Arrows move the key selection, Enter activates the
// focused key, Back cancels and restores the initial value.
//
// Key IDs are stable: "text-entry-key-<char>" for the typed vocabulary and
// "text-entry-key-{left,right,backspace,delete,clear,shift,symbols,done}" for
// the actions. The M2 bitmap font lacks most of that vocabulary, so the
// Add-screen painter needs full ASCII glyph coverage from the typography lane.
class TextEntry {
public:
    enum class Result { None, Submitted, Cancelled };
    // Case/symbol layers reachable from the grid's Shift and Sym keys. Sym
    // cycles Symbols -> Symbols2 -> Lower, so every printable ASCII
    // character is reachable with the remote alone.
    enum class Layer { Lower, Upper, Symbols, Symbols2 };

    static constexpr std::size_t kMaxLength = 2048;
    static constexpr int kColumns = 13; // characters per keyboard row
    // Caret marker in labelText(); display-only, never stored in the value.
    static constexpr char kCaretMark = '|';

    // Edited value; invalid UTF-8, control characters or more than
    // kMaxLength bytes are rejected and the editor starts empty.
    explicit TextEntry(std::string initial = {});

    const Element& root() const { return root_; }
    const FocusGraph& graph() const { return graph_; }
    const std::string& focusedId() const { return focus_.focusedId(); }

    Result handleKey(RemoteKey key, FrameTime now);

    // Pure editing API, independent of the grid so a later hardware-keyboard
    // caller can drive the same state. Rejections return false and change
    // nothing (never a silent truncate or dropped character).
    bool insertChar(char c); // printable ASCII only
    // Committed text from a platform keyboard (LG IME): well-formed printable
    // UTF-8 only, inserted intact at the caret. Invalid sequences, control
    // characters or a value beyond kMaxLength are refused with `error` set and
    // a visible editor error; on refusal nothing changes (never truncated or
    // mangled).
    bool commitUtf8(std::string_view text, std::string& error);
    bool eraseBackward();    // code point before the caret
    bool eraseForward();     // code point at the caret
    bool caretLeft();
    bool caretRight();
    void setLayer(Layer layer);

    const std::string& value() const { return value_; }
    // Byte offset into value(), always on a code point boundary.
    std::size_t cursor() const { return cursor_; }
    Layer layer() const { return layer_; }

    // One-shot copy of the submitted value; empty until a submit is taken.
    std::optional<std::string> takeSubmission();

    void setHint(std::string text);
    void setError(std::string text); // cleared by the next edit
    void setMasked(bool masked);
    bool masked() const { return masked_; }

    // Paint model of the edited line: the value with kCaretMark at the
    // caret, or one '*' per code point when masked.
    std::string labelText() const;

private:
    void rebuild();
    Result activate(std::string_view keyId);
    void recordEdit(); // clears stale error and submission state
    void shiftCase();
    void toggleSymbols();

    std::string initial_;
    std::string value_;
    std::size_t cursor_ = 0;
    Layer layer_ = Layer::Lower;
    bool masked_ = false;
    std::string hint_;
    std::string error_;
    std::optional<std::string> submission_;

    Element root_;
    FocusGraph graph_;
    FocusController focus_;
};

} // namespace ui
