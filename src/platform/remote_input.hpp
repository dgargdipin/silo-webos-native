#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "ui/input.hpp"

namespace platform {

// Wire spelling ("up", "down", ..., "longpress") -> semantic key.
std::optional<ui::RemoteKey> parseRemoteKey(std::string_view name);

// Normalizes raw evdev key events into semantic keys. OK is classified on
// release: short press = Enter, >= 500 ms hold = LongPress. Duplicate OK
// downs while held produce no action; a held Back key also emits one Back on
// press and ignores repeats until release. reset() clears the trackers on
// keyboard leave/removal.
class RemoteInput {
public:
    static constexpr int kLongPressMs = 500;
    std::optional<ui::RemoteKey> onKey(std::uint32_t evdevCode, bool pressed,
                                      ui::FrameTime now);
    void reset();

private:
    bool okDown_ = false;
    ui::FrameTime okDownAt_{};
    bool backDown_ = false;
};

} // namespace platform
