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
    std::string path;
    std::string origin; // how the candidate was chosen, for honest errors
};

std::string envOr(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

std::string errnoText(int err) { return std::strerror(err); }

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
        result.error = candidate.origin + ": " + result.error;
        return result;
    }
    result.path = candidate.path;
    result.durable = true;
    return result;
}

} // namespace

StateDirectory resolveStateDirectoryUnderRoot(const std::string& root) {
    return tryCandidate({root, "root override"});
}

StateDirectory resolveStateDirectory() {
    if (const std::string override = envOr("SILO_STATE_DIR"); !override.empty())
        return tryCandidate({override, "$SILO_STATE_DIR"});

    std::vector<Candidate> candidates;
    if (const std::string appData = envOr("SILO_APP_DATA_DIR"); !appData.empty())
        candidates.push_back({appData, "$SILO_APP_DATA_DIR"});
    candidates.push_back({"/media/developer/.dev.ether.silowebos.native", "/media/developer"});
    candidates.push_back({"/media/internal/.dev.ether.silowebos.native", "/media/internal"});
    if (const std::string xdg = envOr("XDG_STATE_HOME"); !xdg.empty())
        candidates.push_back({xdg + "/silo", "$XDG_STATE_HOME"});
    else if (const std::string home = envOr("HOME"); !home.empty())
        candidates.push_back({home + "/.local/state/silo", "$HOME"});

    std::vector<std::string> failures;
    for (const Candidate& candidate : candidates) {
        StateDirectory result = tryCandidate(candidate);
        if (result.durable) return result;
        failures.push_back(result.error);
    }

    StateDirectory none;
    none.error = "no verified private state directory (session-only):";
    for (const std::string& failure : failures) none.error += " " + failure + ";";
    return none;
}

} // namespace media
