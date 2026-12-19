#include <doctest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ui/glyph_atlas.hpp"

namespace {

// A `w`x`h` field of one coverage value, so a test can tell cells apart and read
// back exactly what it stored.
std::vector<std::uint8_t> blob(int w, int h, std::uint8_t ink) {
    return std::vector<std::uint8_t>((std::size_t)w * (std::size_t)h, ink);
}

ui::GlyphKey key(const void* face, int pixelSize, unsigned glyphIndex) {
    return ui::GlyphKey{face, pixelSize, (std::uint32_t)glyphIndex};
}

} // namespace

TEST_CASE("glyph atlas: cells are keyed by face, size and glyph identity") {
    ui::GlyphAtlas atlas;
    const int faceA = 0, faceB = 0; // distinct addresses, opaque faces
    const std::vector<std::uint8_t> pixels = blob(4, 5, 200);

    const ui::GlyphCell* stored =
        atlas.insert(key(&faceA, 20, 36), 4, 5, /*bearingX=*/1, /*bearingY=*/4, /*advance=*/13,
                     pixels.data(), 4);
    REQUIRE(stored != nullptr);
    CHECK(atlas.size() == 1);
    CHECK(stored->w == 4);
    CHECK(stored->h == 5);
    CHECK(stored->bearingX == 1);
    CHECK(stored->bearingY == 4);
    CHECK(stored->advance == 13);

    // The same key answers from the cache with the same cell and metrics.
    const ui::GlyphCell* hit = atlas.find(key(&faceA, 20, 36));
    REQUIRE(hit != nullptr);
    CHECK(*hit == *stored);

    // Another face, another size or another glyph index is another cell.
    CHECK(atlas.find(key(&faceB, 20, 36)) == nullptr);
    CHECK(atlas.find(key(&faceA, 24, 36)) == nullptr);
    CHECK(atlas.find(key(&faceA, 20, 37)) == nullptr);

    // The coverage landed in the cell the atlas reports.
    const ui::CoverageSurface& sheet = atlas.sheet();
    for (int y = 0; y < stored->h; ++y)
        for (int x = 0; x < stored->w; ++x)
            CHECK(sheet.at(stored->x + x, stored->y + y) == 200);
}

TEST_CASE("glyph atlas: an empty glyph still caches its advance") {
    ui::GlyphAtlas atlas;
    const int face = 0;
    // A space has no coverage but a real pen advance: caching the advance is
    // what keeps a warm word measured without FreeType.
    const ui::GlyphCell* cell = atlas.insert(key(&face, 20, 3), 0, 0, 0, 0, 6, nullptr, 0);
    REQUIRE(cell != nullptr);
    CHECK(cell->w == 0);
    CHECK(cell->h == 0);
    CHECK(cell->advance == 6);
}

TEST_CASE("glyph atlas: capacity is hard and the least recently used cell is reused") {
    ui::GlyphAtlas atlas;
    const int face = 0;
    const std::vector<std::uint8_t> pixels = blob(2, 2, 255);
    const auto add = [&](unsigned glyphIndex) {
        return atlas.insert(key(&face, 20, glyphIndex), 2, 2, 0, 2, 5, pixels.data(), 2);
    };

    for (unsigned i = 0; i < (unsigned)ui::GlyphAtlas::kCapacity; ++i) REQUIRE(add(i) != nullptr);
    CHECK(atlas.size() == (std::size_t)ui::GlyphAtlas::kCapacity);

    // Touch glyph 0 so it is no longer the coldest, then overflow by one cell.
    REQUIRE(atlas.find(key(&face, 20, 0)) != nullptr);
    REQUIRE(add(999) != nullptr);
    CHECK(atlas.size() == (std::size_t)ui::GlyphAtlas::kCapacity);
    CHECK(atlas.find(key(&face, 20, 0)) != nullptr);          // warm cell survived
    CHECK(atlas.find(key(&face, 20, 1)) == nullptr);          // coldest cell reused
    CHECK(atlas.find(key(&face, 20, 999)) != nullptr);

    // A full atlas never grows the sheet past its grid.
    const int rows = (ui::GlyphAtlas::kCapacity + ui::GlyphAtlas::kColumns - 1) /
                     ui::GlyphAtlas::kColumns;
    CHECK(atlas.sheet().width == ui::GlyphAtlas::kColumns * ui::GlyphAtlas::kCellSize);
    CHECK(atlas.sheet().width <= 4096);
    CHECK(atlas.sheet().height <= 4096);
    CHECK(atlas.sheet().height == rows * ui::GlyphAtlas::kCellSize);
}

TEST_CASE("glyph atlas: a glyph larger than a cell is refused, never clipped") {
    ui::GlyphAtlas atlas;
    const int face = 0;
    const std::vector<std::uint8_t> wide = blob(ui::GlyphAtlas::kCellSize + 1, 4, 255);
    CHECK(atlas.insert(key(&face, 72, 40), ui::GlyphAtlas::kCellSize + 1, 4, 0, 4, 80, wide.data(),
                       ui::GlyphAtlas::kCellSize + 1) == nullptr);
    CHECK(atlas.empty());

    const std::vector<std::uint8_t> tall = blob(4, ui::GlyphAtlas::kCellSize + 1, 255);
    CHECK(atlas.insert(key(&face, 72, 41), 4, ui::GlyphAtlas::kCellSize + 1, 0, 90, 10, tall.data(),
                       4) == nullptr);
    CHECK(atlas.empty());
}

TEST_CASE("glyph atlas: the sheet revision moves only when the sheet changes") {
    ui::GlyphAtlas atlas;
    const int face = 0;
    const std::vector<std::uint8_t> pixels = blob(3, 3, 128);
    const unsigned initial = atlas.revision();

    CHECK(atlas.find(key(&face, 20, 36)) == nullptr);
    CHECK(atlas.revision() == initial); // a miss writes nothing, so no upload

    REQUIRE(atlas.insert(key(&face, 20, 36), 3, 3, 0, 3, 9, pixels.data(), 3) != nullptr);
    const unsigned stored = atlas.revision();
    CHECK(stored != initial);

    REQUIRE(atlas.find(key(&face, 20, 36)) != nullptr);
    CHECK(atlas.revision() == stored); // a hit keeps the uploaded texture valid

    atlas.clear();
    CHECK(atlas.empty());
    CHECK(atlas.revision() != stored);
    CHECK(atlas.sheet().height == 0);
    CHECK(atlas.find(key(&face, 20, 36)) == nullptr);
}
