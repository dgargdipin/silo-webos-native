#include <doctest.h>

#include <filesystem>
#include <fstream>

#include "media/sources_model.hpp"

namespace {

struct TempFile {
    std::filesystem::path media;
    std::filesystem::path config;
    TempFile() {
        const auto base = std::filesystem::temp_directory_path();
        media = base / "silo-src-model-media.mkv";
        config = base / "silo-src-model-config.json";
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

} // namespace

TEST_CASE("m3 sources model validates, dedupes and selects") {
    TempFile tmp;
    media::SourcesModel model;
    std::string error;
    REQUIRE(model.load(tmp.config.string(), error));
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
    REQUIRE(model.save(tmp.config.string(), error));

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
