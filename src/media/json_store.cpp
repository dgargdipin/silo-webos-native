#include "media/json_store.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

namespace media {
namespace {

// A library/sources document is tiny; anything this large is not our store.
constexpr std::size_t kMaxDocumentBytes = 4u * 1024u * 1024u;

struct WriteFaultState {
    std::atomic<int> fault{static_cast<int>(WriteFault::None)};
    std::atomic<int> delayMs{0};
};

WriteFaultState& writeFaultState() {
    static WriteFaultState state;
    return state;
}

WriteFault currentWriteFault() {
    return static_cast<WriteFault>(writeFaultState().fault.load());
}

void sleepLikeSlowStorage() {
    if (currentWriteFault() != WriteFault::SlowBarrier) return;
    const int delayMs = writeFaultState().delayMs.load();
    if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
}

std::string errnoText(int err) { return std::strerror(err); }

// "dir/file.json" -> dir and "file.json"; a bare name lives in ".".
void splitPath(const std::string& path, std::string& dir, std::string& base) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        dir = ".";
        base = path;
        return;
    }
    dir = slash == 0 ? "/" : path.substr(0, slash);
    base = path.substr(slash + 1);
}

struct TempFile {
    int fd = -1;
    std::string name;
};

// Unique temp name in the destination directory; O_EXCL makes a collision a
// retry, never a clobber.
TempFile createTemp(int dirFd, const std::string& base, int& error) {
    static std::atomic<unsigned> counter{0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        TempFile temp;
        temp.name = base + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(++counter);
        temp.fd = ::openat(dirFd, temp.name.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (temp.fd >= 0) return temp;
        error = errno;
        if (error != EEXIST) return temp;
    }
    return {};
}

bool writeAll(int fd, const std::string& bytes, int& error) {
    std::size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = errno;
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

void setWriteFault(WriteFault fault, int delayMs) {
    writeFaultState().fault.store(static_cast<int>(fault));
    writeFaultState().delayMs.store(delayMs < 0 ? 0 : delayMs);
}

const char* storeStatusName(StoreStatus status) {
    switch (status) {
        case StoreStatus::Absent: return "absent";
        case StoreStatus::Ok: return "ok";
        case StoreStatus::Inaccessible: return "inaccessible";
        case StoreStatus::Corrupt: return "corrupt";
        case StoreStatus::UnsupportedSchema: return "unsupported-schema";
        case StoreStatus::WriteFailed: return "write-failed";
        case StoreStatus::DurabilityUncertain: return "durability-uncertain";
        case StoreStatus::Repaired: return "repaired";
    }
    return "unknown";
}

StoreRead readJsonStore(const std::string& path) {
    StoreRead result;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        const int err = errno;
        if (err == ENOENT) {
            result.status = StoreStatus::Absent;
            return result;
        }
        result.status = StoreStatus::Inaccessible;
        result.error = path + ": " + errnoText(err);
        return result;
    }
    std::string bytes;
    for (;;) {
        char chunk[4096];
        const ssize_t n = ::read(fd, chunk, sizeof chunk);
        if (n < 0) {
            if (errno == EINTR) continue;
            result.status = StoreStatus::Inaccessible;
            result.error = path + ": read failed: " + errnoText(errno);
            ::close(fd);
            return result;
        }
        if (n == 0) break;
        bytes.append(chunk, static_cast<std::size_t>(n));
        if (bytes.size() > kMaxDocumentBytes) {
            result.status = StoreStatus::Corrupt;
            result.error = path + ": document larger than " + std::to_string(kMaxDocumentBytes) + " bytes";
            ::close(fd);
            return result;
        }
    }
    if (::close(fd) != 0) {
        result.status = StoreStatus::Inaccessible;
        result.error = path + ": close failed: " + errnoText(errno);
        return result;
    }
    try {
        result.document = nlohmann::json::parse(bytes);
    } catch (const std::exception& e) {
        result.status = StoreStatus::Corrupt;
        result.error = path + ": corrupt document: " + e.what();
        return result;
    }
    result.status = StoreStatus::Ok;
    return result;
}

StoreWrite writeJsonStoreAtomic(const std::string& path, const nlohmann::json& document) {
    StoreWrite result;

    // Serialize and re-validate in memory: never truncate the destination for
    // a document we cannot read back ourselves.
    std::string bytes;
    try {
        bytes = document.dump(2) + "\n";
        if (!nlohmann::json::accept(bytes)) {
            result.status = StoreStatus::WriteFailed;
            result.error = path + ": serialized document failed validation";
            return result;
        }
    } catch (const std::exception& e) {
        result.status = StoreStatus::WriteFailed;
        result.error = path + ": cannot serialize document: " + e.what();
        return result;
    }
    // Symmetry with the reader: a document we would refuse to read back must
    // never replace the destination.
    if (bytes.size() > kMaxDocumentBytes) {
        result.status = StoreStatus::WriteFailed;
        result.error = path + ": refusing to write a document larger than " +
                       std::to_string(kMaxDocumentBytes) + " bytes (" +
                       std::to_string(bytes.size()) + ")";
        return result;
    }

    std::string dir;
    std::string base;
    splitPath(path, dir, base);
    if (base.empty()) {
        result.status = StoreStatus::WriteFailed;
        result.error = path + ": no file name";
        return result;
    }
    const int dirFd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) {
        result.status = StoreStatus::Inaccessible;
        result.error = dir + ": cannot open directory: " + errnoText(errno);
        return result;
    }

    int err = 0;
    TempFile temp = createTemp(dirFd, base, err);
    if (temp.fd < 0) {
        result.status = err == EACCES || err == EROFS ? StoreStatus::Inaccessible
                                                      : StoreStatus::WriteFailed;
        result.error = dir + "/" + base + ": cannot create temp file: " + errnoText(err);
        ::close(dirFd);
        return result;
    }

    const auto discard = [&](StoreStatus status, const std::string& why) {
        if (temp.fd >= 0) ::close(temp.fd);
        ::unlinkat(dirFd, temp.name.c_str(), 0);
        ::close(dirFd);
        result.status = status;
        result.error = why;
        return result;
    };

    if (!writeAll(temp.fd, bytes, err))
        return discard(StoreStatus::WriteFailed, dir + "/" + temp.name + ": write failed: " + errnoText(err));
    sleepLikeSlowStorage();
    if (::fsync(temp.fd) != 0)
        return discard(StoreStatus::WriteFailed, dir + "/" + temp.name + ": fsync failed: " + errnoText(errno));
    if (::close(temp.fd) != 0) {
        const int closeErr = errno;
        temp.fd = -1;
        return discard(StoreStatus::WriteFailed,
                       dir + "/" + temp.name + ": close failed: " + errnoText(closeErr));
    }
    temp.fd = -1;

    if (currentWriteFault() == WriteFault::BeforeRename)
        return discard(StoreStatus::WriteFailed,
                       dir + "/" + base + ": rename failed: injected fault (before rename)");
    if (::renameat(dirFd, temp.name.c_str(), dirFd, base.c_str()) != 0)
        return discard(StoreStatus::WriteFailed, dir + "/" + base + ": rename failed: " + errnoText(errno));

    // The new file is in place; only directory metadata durability is unproven.
    // Nothing is unlinked here: the temp name was consumed by the rename.
    if (currentWriteFault() == WriteFault::AfterRename) {
        ::close(dirFd);
        result.status = StoreStatus::DurabilityUncertain;
        result.error = dir + ": rename landed but the directory fsync failed: injected fault";
        return result;
    }
    sleepLikeSlowStorage();
    const int barrierErr = ::fsync(dirFd) != 0 ? errno : 0;
    if (barrierErr != 0) {
        ::close(dirFd);
        result.status = StoreStatus::DurabilityUncertain;
        result.error = dir + ": rename landed but directory fsync failed: " + errnoText(barrierErr);
        return result;
    }
    if (::close(dirFd) != 0) {
        result.status = StoreStatus::DurabilityUncertain;
        result.error = dir + ": close failed after rename: " + errnoText(errno);
        return result;
    }
    result.status = StoreStatus::Ok;
    return result;
}

} // namespace media
