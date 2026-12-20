#include "ui/glyph_atlas.hpp"

#include <algorithm>
#include <cstring>

namespace ui {

std::uint8_t CoverageSurface::at(int x, int y) const {
    if (x < 0 || y < 0 || x >= width || y >= height) return 0;
    return pixels[(std::size_t)y * (std::size_t)stride + (std::size_t)x];
}

std::size_t GlyphKeyHash::operator()(const GlyphKey& key) const {
    std::size_t hash = reinterpret_cast<std::size_t>(key.face);
    hash ^= (std::size_t)key.pixelSize * (std::size_t)0x9E3779B97F4A7C15ull;
    hash ^= (std::size_t)key.glyphIndex + (std::size_t)0x9E3779B97F4A7C15ull + (hash << 6) +
            (hash >> 2);
    return hash;
}

GlyphAtlas::GlyphAtlas() {
    smallCells_.reserve(kSmallCapacity);
    largeCells_.reserve(kLargeCapacity);
    index_.reserve(kCapacity);
    sheet_.width = kSheetWidth;
    sheet_.stride = kSheetWidth;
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
    const int encoded = it->second;
    Entry& entry = encoded >= 0 ? smallCells_[(std::size_t)encoded]
                                : largeCells_[(std::size_t)(-encoded - 1)];
    entry.used = ++tick_;
    if (frameActive_) entry.frame = frame_;
    return &entry.cell;
}

int GlyphAtlas::leastRecentlyUsed(bool large) const {
    const std::vector<Entry>& pool = large ? largeCells_ : smallCells_;
    int slot = -1;
    for (int i = 0; i < (int)pool.size(); ++i) {
        const Entry& entry = pool[(std::size_t)i];
        if (frameActive_ && entry.frame == frame_) continue; // pinned by this frame
        if (slot < 0 || entry.used < pool[(std::size_t)slot].used) slot = i;
    }
    return slot;
}

void GlyphAtlas::growSheet(int minHeight) {
    if (minHeight <= sheet_.height) return;
    sheet_.pixels.resize((std::size_t)sheet_.stride * (std::size_t)minHeight, 0);
    sheet_.height = minHeight;
    ++revision_;
}

int GlyphAtlas::acquireSlot(const GlyphKey& key, bool large) {
    std::vector<Entry>& pool = large ? largeCells_ : smallCells_;
    const int cap = large ? kLargeCapacity : kSmallCapacity;
    const auto it = index_.find(key);
    if (it != index_.end()) {
        const bool existingLarge = it->second < 0;
        if (existingLarge == large) return existingLarge ? (-it->second - 1) : it->second;
        index_.erase(it);
    }
    int slot = 0;
    if ((int)pool.size() < cap) {
        slot = (int)pool.size();
        pool.push_back(Entry{});
    } else {
        slot = leastRecentlyUsed(large);
        if (slot < 0) return -1;
        index_.erase(pool[(std::size_t)slot].key);
    }
    Entry& entry = pool[(std::size_t)slot];
    entry.key = key;
    entry.frame = frameActive_ ? frame_ : 0;
    entry.large = large;
    index_[key] = large ? -(slot + 1) : slot;
    if (large) {
        growSheet(kLargeZoneY + (slot / kColumns + 1) * kCellSize);
    } else {
        growSheet((slot / kSmallColumns + 1) * kSmallCellSize);
    }
    return slot;
}

const GlyphCell* GlyphAtlas::insert(const GlyphKey& key, int w, int h, int bearingX, int bearingY,
                                    int advance, const std::uint8_t* pixels, int pitch) {
    if (w < 0 || h < 0 || w > kCellSize || h > kCellSize) return nullptr;
    if (w > 0 && h > 0 && pixels == nullptr) return nullptr;

    bool large = w > kSmallCellSize || h > kSmallCellSize;
    if (!large && (int)smallCells_.size() >= kSmallCapacity &&
        (int)largeCells_.size() < kLargeCapacity &&
        index_.find(key) == index_.end()) {
        // Fill unused large slots before evicting from the small zone so all
        // kCapacity entries are usable for any glyph size.
        large = true;
    }
    int slot = acquireSlot(key, large);
    if (slot < 0 && !large) {
        large = true;
        slot = acquireSlot(key, true);
    }
    if (slot < 0) return nullptr;
    std::vector<Entry>& pool = large ? largeCells_ : smallCells_;
    Entry& entry = pool[(std::size_t)slot];
    const int cellX = large ? (slot % kColumns) * kCellSize
                            : (slot % kSmallColumns) * kSmallCellSize;
    const int cellY = large ? kLargeZoneY + (slot / kColumns) * kCellSize
                            : (slot / kSmallColumns) * kSmallCellSize;
    const int cellDim = large ? kCellSize : kSmallCellSize;
    // Clear stale pixels if reusing an evicted slot.
    for (int row = 0; row < cellDim && cellY + row < sheet_.height; ++row) {
        std::uint8_t* dst = sheet_.pixels.data() +
                            (std::size_t)(cellY + row) * (std::size_t)sheet_.stride +
                            (std::size_t)cellX;
        std::memset(dst, 0, (std::size_t)cellDim);
    }
    for (int row = 0; w > 0 && row < h; ++row) {
        std::uint8_t* dst = sheet_.pixels.data() +
                            (std::size_t)(cellY + row) * (std::size_t)sheet_.stride +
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
    smallCells_.clear();
    largeCells_.clear();
    index_.clear();
    sheet_.height = 0;
    sheet_.pixels.clear();
    tick_ = 0;
    frameActive_ = false;
    ++revision_;
}

} // namespace ui
