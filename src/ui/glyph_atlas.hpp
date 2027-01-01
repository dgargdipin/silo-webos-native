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

// Bounded glyph cache: one 8-bit coverage sheet split into two fixed-size
// cell zones inside a guaranteed GLES2-safe 2048x2048 texture (4 MiB max):
//   - Small zone: 64x64 cells for normal UI glyphs (<= 64 px bitmap)
//   - Large zone: 128x128 cells for display/title glyphs (> 64 px bitmap)
// This fits 700+ multi-weight glyphs simultaneously while capping GPU memory
// and respecting GL_MAX_TEXTURE_SIZE >= 2048 everywhere.
//
// Cells have no padding, so a painter samples the sheet with nearest-neighbour
// filtering at 1:1 (the cell is exactly the glyph's pixel box); linear
// filtering would bleed a neighbour's ink into a cell edge.
//
// Not thread safe: one atlas belongs to one TextEngine, and a FreeType face
// carries mutable glyph state anyway.
class GlyphAtlas {
public:
    static constexpr int kSheetWidth = 2048;
    // 3-zone atlas inside one guaranteed GLES2-safe 2048x2048 texture (4 MiB max):
    //   - Tiny zone:   32x32 cells (<= 32 px bitmaps: all body/caption/button text)
    //   - Medium zone: 64x64 cells (33..64 px bitmaps: headings & wrapped titles)
    //   - Large zone: 128x128 cells (65..128 px bitmaps: 68-84 px hero titles)
    static constexpr int kTinyCellSize = 32;
    static constexpr int kTinyColumns = kSheetWidth / kTinyCellSize;     // 64
    static constexpr int kTinyRows = 28;                                 // 896 px high
    static constexpr int kTinyCapacity = kTinyColumns * kTinyRows;       // 1792 cells

    static constexpr int kSmallCellSize = 64;
    static constexpr int kSmallColumns = kSheetWidth / kSmallCellSize;   // 32
    static constexpr int kSmallRows = 10;                                // 640 px high
    static constexpr int kSmallZoneY = kTinyRows * kTinyCellSize;        // 896
    static constexpr int kSmallCapacity = kSmallColumns * kSmallRows;    // 320 cells

    static constexpr int kCellSize = 128;
    static constexpr int kColumns = kSheetWidth / kCellSize;             // 16
    static constexpr int kLargeRows = 4;                                 // 512 px high
    static constexpr int kLargeZoneY = kSmallZoneY + kSmallRows * kSmallCellSize; // 1536
    static constexpr int kLargeCapacity = kColumns * kLargeRows;         // 64 cells
    static constexpr int kCapacity = kTinyCapacity + kSmallCapacity + kLargeCapacity; // 2176 cells

    GlyphAtlas();

    // Coverage sheet for a texture upload. Only populated rows are allocated;
    // when any large glyph is cached, rows through the large zone exist.
    const CoverageSurface& sheet() const { return sheet_; }
    // Bumps whenever the sheet's pixels or size change, so an uploader
    // re-uploads only when this differs from the revision it holds.
    unsigned revision() const { return revision_; }
    // Bumps ONLY when existing cell coordinates are invalidated (clear or LRU
    // eviction). Pure additive inserts preserve all previously emitted cells.
    unsigned evictionRevision() const { return evictionRevision_; }
    // Row span [y0, y1) dirtied since `sinceRev`. Returns false if a full
    // texture upload is required (first upload, height grew, or cleared).
    bool dirtyRowsSince(unsigned sinceRev, int& y0, int& y1) const;
    std::size_t size() const { return index_.size(); }
    bool empty() const { return index_.empty(); }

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
    // Pre-allocates the full 2048x2048 sheet once at startup so subsequent
    // glyph inserts always use incremental glTexSubImage2D instead of growing
    // and re-uploading the entire sheet mid-navigation.
    void reserveFullSheet();
    void clear();

private:
    enum class Zone : std::uint8_t { Tiny = 0, Small = 1, Large = 2 };
    struct Entry {
        GlyphKey key;
        GlyphCell cell;
        std::uint64_t used = 0;
        std::uint64_t frame = 0;
        Zone zone = Zone::Tiny;
    };
    struct SlotRef {
        Zone zone = Zone::Tiny;
        int slot = 0;
    };

    std::vector<Entry>& poolFor(Zone z);
    const std::vector<Entry>& poolFor(Zone z) const;
    static int capacityFor(Zone z);
    int acquireSlot(const GlyphKey& key, Zone z);
    int leastRecentlyUsed(Zone z) const;
    void growSheet(int minHeight);

    std::vector<Entry> tinyCells_;
    std::vector<Entry> smallCells_;
    std::vector<Entry> largeCells_;
    std::unordered_map<GlyphKey, SlotRef, GlyphKeyHash> index_;
    CoverageSurface sheet_;
    std::uint64_t tick_ = 0;
    std::uint64_t frame_ = 0;
    bool frameActive_ = false;
    unsigned revision_ = 0;
    unsigned evictionRevision_ = 0;
    struct DirtySpan {
        unsigned rev = 0;
        int y0 = 0;
        int y1 = 0;
        bool full = false;
    };
    std::vector<DirtySpan> dirtyHistory_;
};

} // namespace ui
