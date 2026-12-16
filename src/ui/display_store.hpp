#pragma once

#include <string>

#include "ui/theme.hpp"

namespace ui::display_store {

// Durable, small, versioned sidecar for the local appearance presets. It is
// deliberately separate from library.json/preferences.json/ether.json: older
// builds ignore the extra file (downgrade-safe), and a corrupt or unsupported
// display sidecar can only affect display defaults, never links, progress,
// track preferences or Ether settings.
inline constexpr const char* kFileName = "display.json";

struct Loaded {
    bool ok = true;
    bool present = false;
    theme::DisplaySettings settings;
    std::string error;
};

// Missing/empty path or absent file returns defaults with ok=true. A corrupt
// or unsupported file returns defaults with ok=false and a reason; the file is
// left in place so a save cannot silently overwrite evidence.
Loaded load(const std::string& path);

// Atomic, fsynced replacement. Refuses to overwrite an unreadable/invalid
// existing sidecar (the same isolation contract as the other stores).
bool save(const std::string& path, const theme::DisplaySettings& settings, std::string& error);

} // namespace ui::display_store
