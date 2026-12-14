#include <doctest.h>

#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "media/json_store.hpp"

// The atomic write reports what it actually did: a failure before the rename
// leaves the old document, and a post-rename failure says durability is
// unproven while the new document is already visible. Injected faults keep that
// provable without a real broken disk.

namespace {

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        static int counter = 0;
        path = std::filesystem::temp_directory_path() / ("silo-json-store-" +
                                                         std::to_string(::getpid()) + "-" +
                                                         std::to_string(++counter));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string sub(const std::string& name) const { return (path / name).string(); }
};

// A test that injects a fault always clears it, even when an assertion throws.
struct FaultGuard {
    media::WriteFault fault;
    explicit FaultGuard(media::WriteFault value, int delayMs = 0) : fault(value) {
        media::setWriteFault(value, delayMs);
    }
    ~FaultGuard() { media::setWriteFault(media::WriteFault::None); }
};

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<std::string> entries(const std::filesystem::path& dir) {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(dir))
        names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

} // namespace

TEST_CASE("json store: a pre-rename failure leaves the previous document and no temp file") {
    TempDir tmp;
    const std::string path = tmp.sub("store.json");
    REQUIRE(media::writeJsonStoreAtomic(path, {{"value", 1}}).status == media::StoreStatus::Ok);
    const std::string before = readFile(path);

    {
        FaultGuard fault(media::WriteFault::BeforeRename);
        const media::StoreWrite write = media::writeJsonStoreAtomic(path, {{"value", 2}});
        CHECK(write.status == media::StoreStatus::WriteFailed);
        CHECK_FALSE(write.error.empty());
    }

    CHECK(readFile(path) == before); // nothing changed
    CHECK(entries(tmp.path) == std::vector<std::string>{"store.json"}); // no temp left behind
}

TEST_CASE("json store: a post-rename barrier failure is durability-uncertain and the document is visible") {
    TempDir tmp;
    const std::string path = tmp.sub("store.json");
    REQUIRE(media::writeJsonStoreAtomic(path, {{"value", 1}}).status == media::StoreStatus::Ok);

    {
        FaultGuard fault(media::WriteFault::AfterRename);
        const media::StoreWrite write = media::writeJsonStoreAtomic(path, {{"value", 2}});
        CHECK(write.status == media::StoreStatus::DurabilityUncertain);
        CHECK_FALSE(write.error.empty());
    }

    // The rename landed: the destination already holds the new document, so a
    // caller that kept the old one would be behind its own store.
    const media::StoreRead read = media::readJsonStore(path);
    REQUIRE(read.status == media::StoreStatus::Ok);
    CHECK(read.document.at("value").get<int>() == 2);
    CHECK(entries(tmp.path) == std::vector<std::string>{"store.json"});
}

TEST_CASE("json store: absent storage is inaccessible, never an empty document") {
    TempDir tmp;
    // A plain file where the store's directory should be: the path exists but
    // no document can live there, and that is not an empty store.
    const std::string blocker = tmp.sub("blocker");
    std::ofstream(blocker) << "not a directory";
    const std::string path = blocker + "/store.json";
    const media::StoreRead read = media::readJsonStore(path);
    CHECK(read.status == media::StoreStatus::Inaccessible);
    CHECK_FALSE(read.error.empty());

    const media::StoreWrite write = media::writeJsonStoreAtomic(path, {{"value", 1}});
    CHECK(write.status == media::StoreStatus::Inaccessible);
    CHECK_FALSE(write.error.empty());
}

TEST_CASE("json store: a slow barrier is reported only after it succeeds") {
    TempDir tmp;
    const std::string path = tmp.sub("store.json");
    media::setWriteFault(media::WriteFault::SlowBarrier, 5);
    const media::StoreWrite write = media::writeJsonStoreAtomic(path, {{"value", 1}});
    media::setWriteFault(media::WriteFault::None);
    // Slow is not failed: the document is on disk and its barrier reported ok.
    CHECK(write.status == media::StoreStatus::Ok);
    CHECK(media::readJsonStore(path).document.at("value").get<int>() == 1);
}
