#include "ui/glyph_atlas.hpp"

#include <algorithm>
#include <cstring>

namespace ui {

std::uint8_t CoverageSurface::at(int x, int y) const {
    if (x < 0 || y < 0 || x >= width || y >= height) return 0;
    return pixels[(std::size_t)y * (std::size_t)stride + (std::size_t)x];
}

std::size_t GlyphKeyHash::operator()(const GlyphKey& key) const {
    // Cheap mix of three small fields; the atlas holds at most kCapacity keys,
    // so collisions cost a probe, never correctness.
    std::size_t hash = reinterpret_cast<std::size_t>(key.face);
    hash ^= (std::size_t)key.pixelSize * (std::size_t)0x9E3779B97F4A7C15ull;
    hash ^= (std::size_t)key.glyphIndex + (std::size_t)0x9E3779B97F4A7C15ull + (hash << 6) +
            (hash >> 2);
    return hash;
}

GlyphAtlas::GlyphAtlas() {
    // Reserved once so a warm frame stores nothing: the only allocation left
    // in this type happens at construction.
    cells_.reserve(kCapacity);
    index_.reserve(kCapacity);
    sheet_.width = kColumns * kCellSize;
    sheet_.stride = sheet_.width;
    sheet_.height = 0;
}

void GlyphAtlas::beginFrame() {
    frameActive_ = true;
    ++frame_;
}

void GlyphAtlas::endFrame() { frameActive_ = false; }

const GlyphCell* GlyphAtlas::find(const GlyphKey& key) {
    const auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    Entry& entry = cells_[(std::size_t)it->second];
    entry.used = ++tick_;
    if (frameActive_) entry.frame = frame_;
    return &entry.cell;
}

int GlyphAtlas::leastRecentlyUsed() const {
    int slot = -1;
    for (int i = 0; i < (int)cells_.size(); ++i) {
        const Entry& entry = cells_[(std::size_t)i];
        if (frameActive_ && entry.frame == frame_) continue; // pinned by this frame
        if (slot < 0 || entry.used < cells_[(std::size_t)slot].used) slot = i;
    }
    return slot;
}

void GlyphAtlas::growSheet(int rows) {
    const int height = rows * kCellSize;
    if (height <= sheet_.height) return;
    sheet_.pixels.resize((std::size_t)sheet_.stride * (std::size_t)height, 0);
    sheet_.height = height;
    ++revision_;
}

int GlyphAtlas::acquireSlot(const GlyphKey& key) {
    const auto it = index_.find(key);
    if (it != index_.end()) return it->second;
    int slot = 0;
    if ((int)cells_.size() < kCapacity) {
        slot = (int)cells_.size();
        cells_.push_back(Entry{});
    } else {
        // Full: the least recently used unpinned cell is the one nothing looks
        // at, so reusing it costs at most one later rasterization.
        slot = leastRecentlyUsed();
        if (slot < 0) return -1; // every cell is pinned by the open frame
        index_.erase(cells_[(std::size_t)slot].key);
    }
    cells_[(std::size_t)slot].key = key;
    cells_[(std::size_t)slot].frame = frameActive_ ? frame_ : 0;
    index_[key] = slot;
    growSheet(slot / kColumns + 1);
    return slot;
}

const GlyphCell* GlyphAtlas::insert(const GlyphKey& key, int w, int h, int bearingX, int bearingY,
                                    int advance, const std::uint8_t* pixels, int pitch) {
    if (w < 0 || h < 0 || w > kCellSize || h > kCellSize) return nullptr;
    if (w > 0 && h > 0 && pixels == nullptr) return nullptr;

    const int slot = acquireSlot(key);
    if (slot < 0) return nullptr;
    Entry& entry = cells_[(std::size_t)slot];
    const int cellX = (slot % kColumns) * kCellSize;
    const int cellY = (slot / kColumns) * kCellSize;
    for (int row = 0; w > 0 && row < h; ++row) {
        std::uint8_t* dst = sheet_.pixels.data() + (std::size_t)(cellY + row) * sheet_.stride +
                            (std::size_t)cellX;
        std::memcpy(dst, pixels + (std::ptrdiff_t)row * (std::ptrdiff_t)pitch, (std::size_t)w);
    }
    entry.cell = GlyphCell{cellX, cellY, w, h, bearingX, bearingY, advance};
    entry.used = ++tick_;
    if (frameActive_) entry.frame = frame_;
    ++revision_;
    return &entry.cell;
}

void GlyphAtlas::clear() {
    cells_.clear();
    index_.clear();
    sheet_.height = 0;
    sheet_.pixels.clear();
    tick_ = 0;
    frameActive_ = false;
    ++revision_;
}

} // namespace ui
