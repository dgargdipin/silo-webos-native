#include <doctest.h>

#include <cctype>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ui/text_entry.hpp"

namespace {

using ui::FrameTime;
using ui::RemoteKey;
using ui::TextEntry;

// The grid is two character rows plus the action row; the tests rely only on
// that shape and on the documented key IDs, never on internal positions.
constexpr int kGridRows = 3;

const FrameTime kNow{};

void press(TextEntry& entry, RemoteKey key) { entry.handleKey(key, kNow); }

void pressRepeated(TextEntry& entry, RemoteKey key, int times) {
    for (int i = 0; i < times; ++i) press(entry, key);
}

std::string keyId(char c) { return std::string("text-entry-key-") + c; }

std::set<std::string> actionIds() {
    return {"text-entry-key-left",       "text-entry-key-right", "text-entry-key-backspace",
            "text-entry-key-delete",     "text-entry-key-clear", "text-entry-key-shift",
            "text-entry-key-symbols",    "text-entry-key-done"};
}

std::set<std::string> charIds(std::string_view chars) {
    std::set<std::string> ids;
    for (char c : chars) ids.insert(keyId(c));
    return ids;
}

// Remote-only scan: walk the whole grid with arrows until `id` is focused.
// Reaching every key this way is itself the "no focus traps" guarantee.
bool focusKey(TextEntry& entry, const std::string& id) {
    pressRepeated(entry, RemoteKey::Up, kGridRows);
    for (int row = 0; row < kGridRows; ++row) {
        pressRepeated(entry, RemoteKey::Left, TextEntry::kColumns);
        for (int col = 0; col < TextEntry::kColumns; ++col) {
            if (entry.focusedId() == id) return true;
            press(entry, RemoteKey::Right);
        }
        press(entry, RemoteKey::Down);
    }
    return entry.focusedId() == id;
}

// A real Enter press on the remote over the focused key.
void activate(TextEntry& entry, const std::string& id) {
    REQUIRE(focusKey(entry, id));
    press(entry, RemoteKey::Enter);
}

// Layers are reached from the D-pad: Shift cycles letter cases, Sym toggles
// the symbol layer. Keep pressing the toggle until the wanted key exists.
bool ensureKey(TextEntry& entry, const std::string& id, const std::string& toggle, int tries) {
    for (int i = 0; i < tries && !ui::findElement(entry.root(), id); ++i) activate(entry, toggle);
    return ui::findElement(entry.root(), id) != nullptr;
}

bool typeChar(TextEntry& entry, char c) {
    const std::string id = keyId(c);
    const std::string toggle = std::isalpha(static_cast<unsigned char>(c))
                                   ? "text-entry-key-shift"
                                   : "text-entry-key-symbols";
    if (!ensureKey(entry, id, toggle, 3)) return false;
    if (!focusKey(entry, id)) return false;
    press(entry, RemoteKey::Enter);
    return true;
}

// Grid activations only: no direct value/caret API is used here.
void typeText(TextEntry& entry, std::string_view text) {
    for (char c : text) REQUIRE(typeChar(entry, c));
}

std::string lineText(const TextEntry& entry, std::string_view id) {
    const ui::Element* e = ui::findElement(entry.root(), id);
    return e ? e->text : std::string("<missing>");
}

} // namespace

TEST_CASE("m3 text entry types a complete https url with the remote") {
    TextEntry entry;
    // Both cases, digits, every reserved URL mark, encoded octets, query and
    // fragment, typed through grid activations alone.
    const std::string url = "https://User@cdn.example.com:8443/a-b_c[d]%20e.mkv?x=1&y=~+#frag";
    typeText(entry, url);

    CHECK(entry.value() == url);
    CHECK(entry.cursor() == url.size());
    CHECK(lineText(entry, "text-entry-value") == url + TextEntry::kCaretMark);

    REQUIRE(focusKey(entry, "text-entry-key-done"));
    CHECK(entry.handleKey(RemoteKey::Enter, kNow) == TextEntry::Result::Submitted);
    const auto submitted = entry.takeSubmission();
    REQUIRE(submitted.has_value());
    CHECK(*submitted == url);
    CHECK_FALSE(entry.takeSubmission().has_value()); // taken exactly once
}

TEST_CASE("m3 text entry preserves case and encoded characters") {
    TextEntry entry;
    typeText(entry, "HtTpS://ExAmPle.COM/Path%2F?Q=A1&b=2#Zz");
    CHECK(entry.value() == "HtTpS://ExAmPle.COM/Path%2F?Q=A1&b=2#Zz");

    CHECK(entry.layer() == TextEntry::Layer::Lower);
    activate(entry, "text-entry-key-shift");
    CHECK(entry.layer() == TextEntry::Layer::Upper);
    CHECK(ui::findElement(entry.root(), keyId('q')) == nullptr);
    CHECK(ui::findElement(entry.root(), keyId('Q')) != nullptr);
    activate(entry, "text-entry-key-shift");
    CHECK(entry.layer() == TextEntry::Layer::Lower);
    CHECK(ui::findElement(entry.root(), keyId('q')) != nullptr);

    activate(entry, "text-entry-key-symbols");
    CHECK(entry.layer() == TextEntry::Layer::Symbols);
    for (char c : std::string("0123456789:/?&=.%_-+#@[]~")) CHECK(ui::findElement(entry.root(), keyId(c)) != nullptr);
    activate(entry, "text-entry-key-symbols");
    CHECK(entry.layer() == TextEntry::Layer::Lower);
}

TEST_CASE("m3 text entry arrows move the key selection and the caret keys move the caret") {
    TextEntry entry;
    typeText(entry, "ac");
    CHECK(entry.cursor() == 2);
    CHECK(entry.focusedId() == keyId('c'));

    // D-pad left/right move the grid selection, not the text caret.
    press(entry, RemoteKey::Left);
    CHECK(entry.focusedId() == keyId('b'));
    CHECK(entry.cursor() == 2);
    press(entry, RemoteKey::Right);
    CHECK(entry.focusedId() == keyId('c'));

    // The grid's own caret keys are the remote affordance for the caret.
    activate(entry, "text-entry-key-left");
    CHECK(entry.cursor() == 1);
    CHECK(lineText(entry, "text-entry-value") == "a|c");
    typeChar(entry, 'b');
    CHECK(entry.value() == "abc");
    CHECK(entry.cursor() == 2);
    CHECK(lineText(entry, "text-entry-value") == "ab|c");

    activate(entry, "text-entry-key-right");
    CHECK(entry.cursor() == 3);

    // The caret clamps at both ends instead of dropping or wrapping text.
    pressRepeated(entry, RemoteKey::Left, 1); // only the selection moves
    CHECK(entry.value() == "abc");
    activate(entry, "text-entry-key-left");
    activate(entry, "text-entry-key-left");
    activate(entry, "text-entry-key-left");
    CHECK(entry.cursor() == 0);
    activate(entry, "text-entry-key-right");
    activate(entry, "text-entry-key-right");
    activate(entry, "text-entry-key-right");
    CHECK(entry.cursor() == 3);
    CHECK(entry.value() == "abc");
}

TEST_CASE("m3 text entry backspaces and deletes at the caret") {
    TextEntry entry;
    typeText(entry, "abcd");
    activate(entry, "text-entry-key-left");
    activate(entry, "text-entry-key-left"); // caret between c and d
    CHECK(entry.cursor() == 2);

    activate(entry, "text-entry-key-delete");
    CHECK(entry.value() == "abd");
    CHECK(entry.cursor() == 2);

    activate(entry, "text-entry-key-backspace");
    CHECK(entry.value() == "ad");
    CHECK(entry.cursor() == 1);

    // Edge cases are no-ops, not underflow or wrap-around.
    activate(entry, "text-entry-key-left");
    activate(entry, "text-entry-key-backspace");
    CHECK(entry.value() == "ad");
    CHECK(entry.cursor() == 0);
    activate(entry, "text-entry-key-right");
    activate(entry, "text-entry-key-right");
    activate(entry, "text-entry-key-delete");
    CHECK(entry.value() == "ad");
    CHECK(entry.cursor() == 2);

    activate(entry, "text-entry-key-clear");
    CHECK(entry.value().empty());
    CHECK(entry.cursor() == 0);
    CHECK(lineText(entry, "text-entry-value") == std::string(1, TextEntry::kCaretMark));
}

TEST_CASE("m3 text entry grid has no focus traps") {
    TextEntry entry;
    CHECK(entry.focusedId() == keyId('a'));

    auto scan = [&entry] {
        std::set<std::string> seen;
        pressRepeated(entry, RemoteKey::Up, kGridRows);
        for (int row = 0; row < kGridRows; ++row) {
            pressRepeated(entry, RemoteKey::Left, TextEntry::kColumns);
            for (int col = 0; col < TextEntry::kColumns; ++col) {
                seen.insert(entry.focusedId());
                press(entry, RemoteKey::Right);
            }
            press(entry, RemoteKey::Down);
        }
        return seen;
    };

    const std::set<std::string> actions = actionIds();
    std::set<std::string> lower = charIds("abcdefghijklmnopqrstuvwxyz");
    lower.insert(actions.begin(), actions.end());
    CHECK(scan() == lower);

    activate(entry, "text-entry-key-symbols");
    std::set<std::string> symbols = charIds("0123456789:/?&=.%_-+#@[]~");
    symbols.insert(actions.begin(), actions.end());
    CHECK(scan() == symbols);

    // Exactly one visible focus target, and it is a usable key.
    const ui::Element* focused = ui::findElement(entry.root(), entry.focusedId());
    REQUIRE(focused != nullptr);
    CHECK(focused->focusable);
    CHECK(focused->visible);
    int focusable = 0;
    ui::visitPreorder(entry.root(),
                      [&](const ui::Element& e, const ui::Element*) {
                          if (e.focusable) ++focusable;
                      });
    CHECK(focusable == static_cast<int>(symbols.size()));
}

TEST_CASE("m3 text entry bounds the buffer") {
    const std::string at_bound(TextEntry::kMaxLength, 'a');
    TextEntry entry(at_bound);
    REQUIRE(entry.value().size() == TextEntry::kMaxLength);
    CHECK(typeChar(entry, 'b'));
    CHECK(entry.value() == at_bound); // refused, never truncated
    CHECK(entry.cursor() == TextEntry::kMaxLength);

    // One free byte is usable; the next insert is refused again.
    TextEntry one_short(std::string(TextEntry::kMaxLength - 1, 'a'));
    REQUIRE(typeChar(one_short, 'b'));
    CHECK(one_short.value().size() == TextEntry::kMaxLength);
    CHECK_FALSE(one_short.insertChar('c'));
    CHECK(one_short.value().size() == TextEntry::kMaxLength);

    // Invalid or oversized initial values never reach the buffer.
    CHECK(TextEntry("a\xC3\x28").value().empty());        // truncated UTF-8 sequence
    CHECK(TextEntry(std::string("a\nb")).value().empty()); // control character
    CHECK(TextEntry(std::string(TextEntry::kMaxLength + 1, 'x')).value().empty());
}

TEST_CASE("m3 text entry pure editing api drives value and caret without the grid") {
    TextEntry entry;
    CHECK(entry.focusedId() == keyId('a')); // the grid render model still exists

    REQUIRE(entry.insertChar('h'));
    REQUIRE(entry.insertChar('i'));
    CHECK(entry.value() == "hi");
    CHECK(entry.caretLeft());
    REQUIRE(entry.insertChar('!'));
    CHECK(entry.value() == "h!i");
    CHECK(entry.eraseBackward());
    CHECK(entry.value() == "hi");
    CHECK(entry.eraseForward());
    CHECK(entry.value() == "h");

    CHECK_FALSE(entry.caretRight()); // already at the end
    CHECK_FALSE(entry.eraseForward());
    REQUIRE(entry.caretLeft());
    CHECK_FALSE(entry.caretLeft());
    CHECK_FALSE(entry.eraseBackward());

    // Only printable ASCII reaches the buffer; nothing is silently dropped.
    CHECK_FALSE(entry.insertChar('\n'));
    CHECK_FALSE(entry.insertChar(static_cast<char>(0xC3)));
    CHECK(entry.value() == "h");

    entry.setLayer(TextEntry::Layer::Upper);
    CHECK(entry.layer() == TextEntry::Layer::Upper);
    CHECK(ui::findElement(entry.root(), keyId('H')) != nullptr);
    entry.setLayer(TextEntry::Layer::Lower);
    CHECK(ui::findElement(entry.root(), keyId('h')) != nullptr);

    // The grid and the pure API share one buffer and one caret.
    CHECK(lineText(entry, "text-entry-value") == "|h");
}

TEST_CASE("m3 text entry edits whole code points") {
    TextEntry entry("caf\xC3\xA9"); // "café": caret arithmetic is byte-based
    REQUIRE(entry.value() == "caf\xC3\xA9");
    CHECK(entry.cursor() == 5);

    CHECK(entry.caretLeft());
    CHECK(entry.cursor() == 3); // before the two-byte code point, never inside it
    CHECK(entry.eraseForward());
    CHECK(entry.value() == "caf");
    CHECK(entry.cursor() == 3);
}

TEST_CASE("m3 text entry masked mode never exposes the value") {
    TextEntry entry;
    typeText(entry, "aB:7");
    entry.setMasked(true);
    CHECK(entry.masked());

    const std::string sensitive = "aB:7";
    const std::string label = lineText(entry, "text-entry-value");
    CHECK(label == std::string("****") + TextEntry::kCaretMark);
    CHECK(label.find(sensitive) == std::string::npos);

    activate(entry, "text-entry-key-left");
    CHECK(lineText(entry, "text-entry-value") == "***|*");

    // No element text or stable ID carries the value for debug/state readers.
    ui::visitPreorder(entry.root(), [&](const ui::Element& e, const ui::Element*) {
        CHECK(e.text.find(sensitive) == std::string::npos);
        CHECK(e.id.find(sensitive) == std::string::npos);
    });

    // The real value is still what the caller receives on submit.
    activate(entry, "text-entry-key-done");
    CHECK(entry.takeSubmission() == sensitive);
    entry.setMasked(false);
    CHECK(lineText(entry, "text-entry-value") == "aB:|7");
}

TEST_CASE("m3 text entry cancel discards changes") {
    TextEntry entry;
    typeText(entry, "http://dirty");
    entry.setError("Scheme unsupported");
    REQUIRE(ui::findElement(entry.root(), "text-entry-error") != nullptr);

    CHECK(entry.handleKey(RemoteKey::Back, kNow) == TextEntry::Result::Cancelled);
    CHECK(entry.value().empty());
    CHECK(entry.cursor() == 0);
    CHECK(entry.layer() == TextEntry::Layer::Lower);
    CHECK(ui::findElement(entry.root(), "text-entry-error") == nullptr);
    CHECK_FALSE(entry.takeSubmission().has_value());

    // The editor stays usable, and nothing from the cancelled edit survives.
    CHECK(typeChar(entry, 'x'));
    CHECK(entry.value() == "x");
    CHECK_FALSE(entry.takeSubmission().has_value());

    // Editing an existing value restores it rather than clearing it.
    TextEntry edit("http://keep");
    REQUIRE(typeChar(edit, 'x'));
    CHECK(edit.value() == "http://keepx");
    CHECK(edit.handleKey(RemoteKey::Back, kNow) == TextEntry::Result::Cancelled);
    CHECK(edit.value() == "http://keep");
    CHECK(edit.cursor() == edit.value().size());
}

TEST_CASE("m3 text entry surfaces hint and error lines") {
    TextEntry entry;
    CHECK(ui::findElement(entry.root(), "text-entry-hint") == nullptr);
    entry.setHint("Enter an http(s) URL");
    CHECK(lineText(entry, "text-entry-hint") == "Enter an http(s) URL");

    entry.setError("Scheme unsupported");
    CHECK(lineText(entry, "text-entry-error") == "Scheme unsupported");

    // A new edit retires the stale error but keeps the hint.
    typeChar(entry, 'h');
    CHECK(ui::findElement(entry.root(), "text-entry-error") == nullptr);
    CHECK(ui::findElement(entry.root(), "text-entry-hint") != nullptr);
}
