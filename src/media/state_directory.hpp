#pragma once

#include <string>

namespace media {

// Result of resolving a private, writable, persistent directory for app state.
// `durable == false` (with a non-empty error and an empty path) means the
// session is session-only: callers must say so, never fall back to /tmp.
struct StateDirectory {
    std::string path;
    bool durable = false;
    std::string error;
};

// Probes, in order: $SILO_STATE_DIR, the platform-provided private app data
// dir ($SILO_APP_DATA_DIR), /media/developer/.dev.ether.silowebos.native,
// /media/internal/.dev.ether.silowebos.native, then $XDG_STATE_HOME/silo or
// $HOME/.local/state/silo. An explicit $SILO_STATE_DIR is authoritative: if it
// does not verify, the result is session-only rather than a quiet relocation.
StateDirectory resolveStateDirectory();

// Test-only: probes `root` exactly like $SILO_STATE_DIR, no other candidates.
StateDirectory resolveStateDirectoryUnderRoot(const std::string& root);

} // namespace media
