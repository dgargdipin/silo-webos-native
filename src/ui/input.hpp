#pragma once

namespace ui {

// Semantic remote keys; the platform layer normalizes Wayland key codes.
enum class RemoteKey { Up, Down, Left, Right, Enter, Back, LongPress };
enum class Direction { Up, Down, Left, Right };

} // namespace ui
