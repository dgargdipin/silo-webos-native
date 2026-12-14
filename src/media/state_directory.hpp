#pragma once

#include <string>
#include <vector>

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

// One candidate, as probed: the label names the location without a full path,
// so a device can report which of them it has permission to use.
struct StateDirectoryAttempt {
    std::string id;      // e.g. "app-data", "var-palm", "cryptofs"
    bool durable = false;
    std::string reason;  // empty when durable
};

// Probes every candidate the resolver would try and reports each outcome. The
// resolver itself stops at the first verified candidate; this reports all of
// them so a device that persists nothing can name why - no rebuild, no path.
std::vector<StateDirectoryAttempt> probeStateDirectoryCandidates();

// Test-only: probes `root` exactly like $SILO_STATE_DIR, no other candidates.
StateDirectory resolveStateDirectoryUnderRoot(const std::string& root);

} // namespace media
