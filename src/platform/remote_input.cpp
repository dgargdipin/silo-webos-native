#include "platform/remote_input.hpp"

#include <chrono>

#include <linux/input.h>

namespace platform {

std::optional<ui::RemoteKey> parseRemoteKey(std::string_view name) {
    if (name == "up") return ui::RemoteKey::Up;
    if (name == "down") return ui::RemoteKey::Down;
    if (name == "left") return ui::RemoteKey::Left;
    if (name == "right") return ui::RemoteKey::Right;
    if (name == "enter") return ui::RemoteKey::Enter;
    if (name == "back") return ui::RemoteKey::Back;
    if (name == "longpress") return ui::RemoteKey::LongPress;
    return std::nullopt;
}

std::optional<ui::RemoteKey> RemoteInput::onKey(std::uint32_t evdevCode, bool pressed,
                                               ui::FrameTime now) {
    const bool okCode = evdevCode == KEY_OK || evdevCode == KEY_ENTER || evdevCode == KEY_KPENTER;
    if (okCode) {
        if (pressed) {
            if (okDown_) return std::nullopt; // duplicate down while held
            okDown_ = true;
            okDownAt_ = now;
            return std::nullopt;
        }
        if (!okDown_) return std::nullopt;
        okDown_ = false;
        const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(now - okDownAt_);
        return held.count() >= kLongPressMs ? ui::RemoteKey::LongPress : ui::RemoteKey::Enter;
    }
    if (!pressed) return std::nullopt; // arrows/back act on press only
    switch (evdevCode) {
        case KEY_UP: return ui::RemoteKey::Up;
        case KEY_DOWN: return ui::RemoteKey::Down;
        case KEY_LEFT: return ui::RemoteKey::Left;
        case KEY_RIGHT: return ui::RemoteKey::Right;
        case KEY_BACK:
        case KEY_ESC:
        case KEY_EXIT: // some remotes send the TV's exit key for Back
            return ui::RemoteKey::Back;
        default: return std::nullopt;
    }
}

void RemoteInput::reset() {
    okDown_ = false;
    okDownAt_ = {};
}

} // namespace platform
