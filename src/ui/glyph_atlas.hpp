#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ui {

// 8-bit coverage bitmap: one byte per pixel, row-major, 0 = no ink, 255 =
// full ink. Size and stride are both explicit so an uploader never guesses.
// The atlas sheet and a rasterized text run are the same record on purpose: a
// painter composites either one without a conversion.
struct CoverageSurface {
    int width = 0;
    int height = 0;
    int stride = 0;
    std::vector<std::uint8_t> pixels;

    std::uint8_t at(int x, int y) const;
};

// Identity of one cached glyph: the face it was rasterized from, the em size
// that face was set to, and the face's own glyph index. Keying on the glyph
// index means two code points a font aliases to one outline (.notdef
// included) share a cell, and two faces never collide.
struct GlyphKey {
    const void* face = nullptr;
    int pixelSize = 0;
    std::uint32_t glyphIndex = 0;
    bool operator==(const GlyphKey&) const = default;
};

struct GlyphKeyHash {
    std::size_t operator()(const GlyphKey& key) const;
};

// Where one glyph's coverage sits in the atlas sheet, plus the metrics that
// place it: FreeType's bitmap_left/bitmap_top and its advance, both in whole
// pixels, so a painter never re-measures or re-rasterizes a warm glyph.
struct GlyphCell {
    int x = 0, y = 0, w = 0, h = 0; // coverage rect inside the sheet
    int bearingX = 0, bearingY = 0; // pen -> coverage origin, pixels
    int advance = 0;                // pen advance, pixels
    bool operator==(const GlyphCell&) const = default;
};

// Bounded glyph cache: one 8-bit coverage sheet cut into a fixed grid of
// cells, one cell per glyph, plus the advance that came with the
// rasterization. Capacity is hard (kCapacity cells): a miss on a full atlas
// reuses the least recently used cell, so neither the sheet nor the cell table
// grows past the grid.
//
// Cells have no padding, so a painter samples the sheet with nearest-neighbour
// filtering at 1:1 (the cell is exactly the glyph's pixel box); linear
// filtering would bleed a neighbour's ink into a cell edge.
//
// Not thread safe: one atlas belongs to one TextEngine, and a FreeType face
// carries mutable glyph state anyway.
class GlyphAtlas {
public:
    // A 128 px cell holds every glyph of the role-sized faces used in
    // production, including a 105 px Large-title glyph; anything larger is
    // refused rather than clipped (see insert).
    static constexpr int kCellSize = 128;
    // Bound both axes, not only bytes: a long, thin atlas can exceed the GPU's
    // texture dimension even when it fits in memory.
    static constexpr int kColumns = 24;
    static constexpr int kCapacity = 768; // hard cap, cells
    static_assert(kColumns * kCellSize <= 4096 &&
                  ((kCapacity + kColumns - 1) / kColumns) * kCellSize <= 4096);

    GlyphAtlas();

    // Coverage sheet for a texture upload. Only its first
    // ceil(size()/kColumns) rows are populated; the rest is not allocated.
    const CoverageSurface& sheet() const { return sheet_; }
    // Bumps whenever the sheet's pixels or size change, so an uploader
    // re-uploads only when this differs from the revision it holds.
    unsigned revision() const { return revision_; }
    std::size_t size() const { return cells_.size(); }
    bool empty() const { return cells_.empty(); }

    // While a frame is open every cell touched by that frame is pinned: the
    // LRU replacement may only reuse cells from an earlier frame, so a glyph
    // placement already emitted this frame can never be invalidated. If every
    // cell is pinned the insert is refused (nullptr), never a silent clobber.
    void beginFrame();
    void endFrame();
    bool frameActive() const { return frameActive_; }

    // Null when `key` is not cached. A hit refreshes the cell's LRU stamp.
    const GlyphCell* find(const GlyphKey& key);
    // Stores one rasterized glyph and returns its cell. Null when the bitmap
    // does not fit a cell: the caller keeps that glyph out of the atlas and
    // draws it directly, so an oversized glyph is never silently clipped.
    const GlyphCell* insert(const GlyphKey& key, int w, int h, int bearingX, int bearingY,
                            int advance, const std::uint8_t* pixels, int pitch);
    void clear();

private:
    struct Entry {
        GlyphKey key;
        GlyphCell cell;
        std::uint64_t used = 0;
        std::uint64_t frame = 0;
    };

    int acquireSlot(const GlyphKey& key);
    int leastRecentlyUsed() const;
    void growSheet(int rows);

    std::vector<Entry> cells_;
    std::unordered_map<GlyphKey, int, GlyphKeyHash> index_;
    CoverageSurface sheet_;
    std::uint64_t tick_ = 0;
    std::uint64_t frame_ = 0;
    bool frameActive_ = false;
    unsigned revision_ = 0;
};

} // namespace ui
