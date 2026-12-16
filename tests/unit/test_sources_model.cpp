#include <doctest.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "media/sources_model.hpp"

namespace {

struct TempFile {
    std::filesystem::path media;
    std::filesystem::path config;
    TempFile() {
        static int counter = 0;
        const auto base = std::filesystem::temp_directory_path();
        const std::string tag = std::to_string(::getpid()) + "-" + std::to_string(++counter);
        media = base / ("silo-src-model-media-" + tag + ".mkv");
        config = base / ("silo-src-model-config-" + tag + ".json");
        std::ofstream(media) << "x";
        std::error_code ec;
        std::filesystem::remove(config, ec);
    }
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(media, ec);
        std::filesystem::remove(config, ec);
    }
};

std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE("m3 sources model validates, dedupes and selects") {
    TempFile tmp;
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.load(tmp.config.string(), error));
    CHECK(model.status() == media::StoreStatus::Absent);
    CHECK(model.selected() == nullptr);
    REQUIRE(model.add(tmp.media.string(), error));
    REQUIRE(model.add("http://192.168.1.5:8766/movie.mkv", error));
    CHECK(model.sources().size() == 2);
    CHECK(model.selectedIndex() == 0);
    CHECK(model.selected()->uri == tmp.media.string());
    // Duplicates and inaccessible/unsupported sources are refused.
    CHECK_FALSE(model.add(tmp.media.string(), error));
    CHECK(error.find("already") != std::string::npos);
    CHECK_FALSE(model.add((tmp.media.parent_path() / "missing.mkv").string(), error));
    CHECK_FALSE(model.add("smb://nas/share/x.mkv", error));
    CHECK(model.sources().size() == 2);
}

TEST_CASE("m3 sources model selection clamps and survives removal") {
    TempFile tmp;
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(tmp.media.string(), error));
    REQUIRE(model.add("https://host/a.mkv", error));
    REQUIRE(model.add("http://host/b.mkv", error));
    model.moveSelection(1);
    CHECK(model.selectedIndex() == 1);
    model.moveSelection(99);
    CHECK(model.selectedIndex() == 2); // clamped
    model.moveSelection(-99);
    CHECK(model.selectedIndex() == 0);
    REQUIRE(model.remove(tmp.media.string()));
    CHECK(model.selectedIndex() == 0);
    CHECK(model.selected()->uri == "https://host/a.mkv");
    REQUIRE(model.remove("https://host/a.mkv"));
    REQUIRE(model.remove("http://host/b.mkv"));
    CHECK(model.selected() == nullptr); // empty list has no selection
}

TEST_CASE("m3 sources model persists across loads") {
    TempFile tmp;
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(tmp.media.string(), error));
    REQUIRE(model.add("http://host/a.mkv", error));
    model.select(1);
    REQUIRE(model.save(tmp.config.string()).status == media::StoreStatus::Ok);
    CHECK(model.status() == media::StoreStatus::Ok);

    media::SourcesModel loaded;
    REQUIRE(loaded.load(tmp.config.string(), error));
    REQUIRE(loaded.sources().size() == 2);
    CHECK(loaded.selectedIndex() == 1);
    CHECK(loaded.selected()->uri == "http://host/a.mkv");
    // The local file still resolves on load; a removed file shows unavailable.
    CHECK(loaded.sources()[0].available);
    std::filesystem::remove(tmp.media);
    media::SourcesModel reloaded;
    REQUIRE(reloaded.load(tmp.config.string(), error));
    CHECK_FALSE(reloaded.sources()[0].available);
}

TEST_CASE("m3 sources model caps the list with an explicit error") {
    TempFile tmp;
    media::SourcesModel model;
    std::string error;
    for (std::size_t i = 0; i < media::SourcesModel::kMaxSources; ++i)
        REQUIRE(model.add("http://host/s" + std::to_string(i) + ".mkv", error));
    CHECK(model.sources().size() == media::SourcesModel::kMaxSources);
    CHECK_FALSE(model.add("http://host/one-too-many.mkv", error));
    CHECK(error.find("limit") != std::string::npos);
    CHECK(model.sources().size() == media::SourcesModel::kMaxSources);

    // A file beyond the cap is schema-invalid, not silently truncated.
    std::string doc = R"({"version": 1, "sources": [)";
    for (std::size_t i = 0; i < media::SourcesModel::kMaxSources + 1; ++i) {
        if (i) doc += ",";
        doc += R"({"uri": "http://host/f)" + std::to_string(i) + R"(.mkv"})";
    }
    doc += "]}";
    std::ofstream(tmp.config, std::ios::binary | std::ios::trunc) << doc;
    media::SourcesModel oversized;
    CHECK_FALSE(oversized.load(tmp.config.string(), error));
    CHECK(oversized.status() == media::StoreStatus::UnsupportedSchema);
    CHECK(error.find("too many sources") != std::string::npos);
}

TEST_CASE("m3 sources model reports corruption and never overwrites it") {
    TempFile tmp;
    const std::string corrupt = R"({"version": 1, "sources": {}})";
    std::ofstream(tmp.config, std::ios::binary | std::ios::trunc) << corrupt;
    media::SourcesModel model;
    std::string error;
    CHECK_FALSE(model.load(tmp.config.string(), error));
    CHECK(model.status() == media::StoreStatus::UnsupportedSchema);
    CHECK(model.needsReset());
    CHECK(model.sources().empty());
    CHECK(model.selected() == nullptr);
    // Never silently replaced, and the refusal says how to recover.
    const media::StoreWrite refused = model.save(tmp.config.string());
    CHECK(refused.status == media::StoreStatus::WriteFailed);
    CHECK(refused.error.find("reset") != std::string::npos);
    CHECK(readFile(tmp.config) == corrupt);

    model.reset();
    CHECK_FALSE(model.needsReset());
    REQUIRE(model.add(tmp.media.string(), error));
    REQUIRE(model.save(tmp.config.string()).status == media::StoreStatus::Ok);
    CHECK(readFile(tmp.config).find(tmp.media.string()) != std::string::npos);
}

TEST_CASE("m3 a source save reports durability-uncertain after a post-rename failure") {
    TempFile tmp;
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add(tmp.media.string(), error));
    REQUIRE(model.save(tmp.config.string()).status == media::StoreStatus::Ok);

    // The rename lands and only its barrier fails: the file already holds the
    // new list, so the outcome must say exactly that instead of "rejected".
    media::setWriteFault(media::WriteFault::AfterRename);
    REQUIRE(model.add("http://host/second.mkv", error));
    const media::StoreWrite write = model.save(tmp.config.string());
    media::setWriteFault(media::WriteFault::None);
    CHECK(write.status == media::StoreStatus::DurabilityUncertain);
    CHECK_FALSE(write.error.empty());

    media::SourcesModel reread;
    REQUIRE(reread.load(tmp.config.string(), error));
    REQUIRE(reread.sources().size() == 2);
    CHECK(reread.sources()[1].uri == "http://host/second.mkv");
}

TEST_CASE("m3 a link's scheme case cannot create a duplicate source") {
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add("http://host/movie.mkv", error));
    // The same source, spelled with an upper-case scheme: rejected as a
    // duplicate, because the store keeps the normalised spelling.
    CHECK_FALSE(model.add("HTTP://host/movie.mkv", error));
    CHECK(error == "source already added");
    CHECK(model.sources().size() == 1);
    // Removal accepts either spelling and still removes the one source.
    CHECK(model.remove("HtTp://host/movie.mkv"));
    CHECK(model.sources().empty());
}


TEST_CASE("m3 sources model removes by stable id rather than a row index") {
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.add("http://host/a.mkv", error));
    REQUIRE(model.add("http://host/b.mkv", error));
    const std::string b = model.sources()[1].sourceId;
    const std::string a = model.sources()[0].sourceId;
    REQUIRE_FALSE(a.empty());
    REQUIRE_FALSE(b.empty());
    REQUIRE(model.removeById(a));
    REQUIRE(model.sources().size() == 1);
    CHECK(model.sources()[0].sourceId == b);
    CHECK_FALSE(model.removeById(a)); // gone: never removes the surviving row
    CHECK(model.sources().size() == 1);
}
