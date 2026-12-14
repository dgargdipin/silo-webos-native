#include "media/state_directory.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <vector>

namespace media {
namespace {

struct Candidate {
    std::string id;     // stable label, safe to publish
    std::string path;
    std::string origin; // how the candidate was chosen, for honest errors
};

std::string envOr(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

std::string errnoText(int err) { return std::strerror(err); }

// The directory holding this executable, without following a symlink out of the
// app tree. Empty when it cannot be determined.
std::string selfDirectory() {
    char buffer[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (n <= 0) return {};
    buffer[n] = '\0';
    std::string path(buffer);
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos || slash == 0) return {};
    return path.substr(0, slash);
}

// Creates the directory if needed, then proves it is a real (non-symlink)
// directory owned by this process, tightens it to 0700 and writes a probe file.
bool probeDirectory(const std::string& path, std::string& error) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) {
        error = path + ": cannot create: " + ec.message();
        return false;
    }
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        error = path + ": " + errnoText(errno);
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        error = path + ": is a symlink";
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        error = path + ": not a directory";
        return false;
    }
    if (st.st_uid != ::geteuid()) {
        error = path + ": owned by uid " + std::to_string(st.st_uid) + ", not " +
                std::to_string(::geteuid());
        return false;
    }
    if ((st.st_mode & 0777) != 0700 && ::chmod(path.c_str(), 0700) != 0) {
        error = path + ": cannot set mode 0700: " + errnoText(errno);
        return false;
    }
    const std::string probe = path + "/.silo-state-probe." + std::to_string(::getpid());
    const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = path + ": cannot create a file: " + errnoText(errno);
        return false;
    }
    const bool wrote = ::write(fd, "x", 1) == 1;
    const int writeErr = wrote ? 0 : errno;
    const bool closed = ::close(fd) == 0;
    ::unlink(probe.c_str());
    if (!wrote) {
        error = path + ": cannot write: " + errnoText(writeErr);
        return false;
    }
    if (!closed) {
        error = path + ": probe close failed";
        return false;
    }
    return true;
}

StateDirectory tryCandidate(const Candidate& candidate) {
    StateDirectory result;
    if (!probeDirectory(candidate.path, result.error)) {
        result.error = candidate.id + " (" + candidate.origin + "): " + result.error;
        return result;
    }
    result.path = candidate.path;
    result.durable = true;
    return result;
}

} // namespace

StateDirectory resolveStateDirectoryUnderRoot(const std::string& root) {
    return tryCandidate({"override", root, "root override"});
}

std::vector<Candidate> candidateList() {
    std::vector<Candidate> candidates;
    // An explicit $SILO_STATE_DIR is authoritative: it is the only candidate
    // then, so a misconfigured device fails loudly instead of relocating.
    if (const std::string override = envOr("SILO_STATE_DIR"); !override.empty())
        return {{"override", override, "$SILO_STATE_DIR"}};
    if (const std::string appData = envOr("SILO_APP_DATA_DIR"); !appData.empty())
        candidates.push_back({"app-data", appData, "$SILO_APP_DATA_DIR"});
    // webOS private data locations, most conventional first. Each is probed
    // (create, own, 0700, write, close) rather than assumed.
    candidates.push_back({"var-palm", "/var/palm/data/dev.ether.silowebos.native", "/var/palm/data"});
    candidates.push_back({"cryptofs",
                          "/media/cryptofs/apps/usr/palm/applications/dev.ether.silowebos.native",
                          "/media/cryptofs"});
    // Dev-mode roots the packaged app may own, then the plain install root.
    candidates.push_back({"dev-apps", "/media/developer/apps/dev.ether.silowebos.native",
                          "/media/developer/apps"});
    candidates.push_back({"dev-home", "/media/developer/.dev.ether.silowebos.native",
                          "/media/developer"});
    candidates.push_back({"media-internal", "/media/internal/.dev.ether.silowebos.native",
                          "/media/internal"});
    // The directory the app was installed into (a dev-mode app can sometimes
    // own its own tree; the probe decides, not the assumption).
    if (const std::string self = selfDirectory(); !self.empty())
        candidates.push_back({"install-dir", self + "/state", "own install directory"});
    candidates.push_back({"prisoner", "/home/prisoner/.dev.ether.silowebos.native",
                          "/home/prisoner"});
    if (const std::string xdg = envOr("XDG_STATE_HOME"); !xdg.empty())
        candidates.push_back({"xdg", xdg + "/silo", "$XDG_STATE_HOME"});
    else if (const std::string home = envOr("HOME"); !home.empty())
        candidates.push_back({"home", home + "/.local/state/silo", "$HOME"});
    return candidates;
}

StateDirectory resolveStateDirectory() {
    std::vector<std::string> failures;
    for (const Candidate& candidate : candidateList()) {
        StateDirectory result = tryCandidate(candidate);
        if (result.durable) return result;
        failures.push_back(result.error);
    }

    StateDirectory none;
    none.error = "no verified private state directory (session-only):";
    for (const std::string& failure : failures) none.error += " " + failure + ";";
    return none;
}

std::vector<StateDirectoryAttempt> probeStateDirectoryCandidates() {
    std::vector<StateDirectoryAttempt> out;
    for (const Candidate& candidate : candidateList()) {
        const StateDirectory result = tryCandidate(candidate);
        out.push_back({candidate.id, result.durable, result.error});
    }
    return out;
}

} // namespace media
