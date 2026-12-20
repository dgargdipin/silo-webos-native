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
    // LG webOS Magic Remotes send Back as KEY_PREVIOUS (412 / 0x19c) over
    // Wayland, while desktop/IR remotes may send KEY_BACK (158), KEY_ESC (1),
    // or KEY_EXIT (174).
    const bool backCode = evdevCode == KEY_BACK || evdevCode == KEY_PREVIOUS ||
                          evdevCode == KEY_ESC || evdevCode == KEY_EXIT;
    if (backCode) {
        if (!pressed) {
            backDown_ = false;
            return std::nullopt;
        }
        if (backDown_) return std::nullopt; // key repeat: one physical Back only
        backDown_ = true;
        return ui::RemoteKey::Back;
    }
    if (!pressed) return std::nullopt; // arrows act on press only
    switch (evdevCode) {
        case KEY_UP: return ui::RemoteKey::Up;
        case KEY_DOWN: return ui::RemoteKey::Down;
        case KEY_LEFT: return ui::RemoteKey::Left;
        case KEY_RIGHT: return ui::RemoteKey::Right;
        default: return std::nullopt;
    }
}

void RemoteInput::reset() {
    okDown_ = false;
    okDownAt_ = {};
    backDown_ = false;
}

} // namespace platform
