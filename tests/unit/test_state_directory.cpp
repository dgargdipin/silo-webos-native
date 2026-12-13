#include <doctest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "media/state_directory.hpp"

namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() /
               ("silo-state-" + std::to_string(::getpid()) + "-" + std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ec);
        std::filesystem::remove_all(path, ec);
    }
};

std::string envValue(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

} // namespace

TEST_CASE("m3 state directory verifies a writable private directory") {
    TempDir tmp;
    const media::StateDirectory dir = media::resolveStateDirectoryUnderRoot((tmp.path / "state").string());
    REQUIRE(dir.durable);
    CHECK(dir.error.empty());
    struct stat st {};
    REQUIRE(::lstat(dir.path.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700); // private by construction
    CHECK(st.st_uid == ::geteuid());
    // The probe file proves writability and is cleaned up.
    std::size_t entries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir.path)) {
        (void)entry;
        ++entries;
    }
    CHECK(entries == 0);
}

TEST_CASE("m3 state directory rejects symlinks, files and unusable roots") {
    TempDir tmp;
    const std::filesystem::path real = tmp.path / "real";
    std::filesystem::create_directories(real);
    const std::filesystem::path link = tmp.path / "link";
    std::filesystem::create_directory_symlink(real, link);
    const media::StateDirectory viaLink = media::resolveStateDirectoryUnderRoot(link.string());
    CHECK_FALSE(viaLink.durable);
    CHECK(viaLink.path.empty());
    CHECK(viaLink.error.find("symlink") != std::string::npos);

    const std::filesystem::path file = tmp.path / "file";
    std::ofstream(file) << "x";
    // A regular file in the way cannot become a directory.
    const media::StateDirectory underFile = media::resolveStateDirectoryUnderRoot(file.string());
    CHECK_FALSE(underFile.durable);
    CHECK(underFile.path.empty());
    CHECK_FALSE(underFile.error.empty());
}

TEST_CASE("m3 an explicit state override never silently relocates") {
    TempDir tmp;
    const std::string previous = envValue("SILO_STATE_DIR");
    const std::string explicitDir = (tmp.path / "explicit").string();
    ::setenv("SILO_STATE_DIR", explicitDir.c_str(), 1);
    const media::StateDirectory ok = media::resolveStateDirectory();
    CHECK(ok.durable);
    CHECK(ok.path == explicitDir);

    // An unusable override is session-only: no fallback to another candidate.
    const std::filesystem::path file = tmp.path / "not-a-dir";
    std::ofstream(file) << "x";
    ::setenv("SILO_STATE_DIR", file.string().c_str(), 1);
    const media::StateDirectory refused = media::resolveStateDirectory();
    CHECK_FALSE(refused.durable);
    CHECK(refused.path.empty());
    CHECK(refused.error.find("$SILO_STATE_DIR") != std::string::npos);

    if (previous.empty())
        ::unsetenv("SILO_STATE_DIR");
    else
        ::setenv("SILO_STATE_DIR", previous.c_str(), 1);
}
