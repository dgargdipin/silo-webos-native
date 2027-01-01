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
    tinyCells_.reserve(256);
    smallCells_.reserve(128);
    largeCells_.reserve(kLargeCapacity);
    index_.reserve(512);
    sheet_.width = kSheetWidth;
    sheet_.stride = kSheetWidth;
    sheet_.height = 0;
}

std::vector<GlyphAtlas::Entry>& GlyphAtlas::poolFor(Zone z) {
    if (z == Zone::Tiny) return tinyCells_;
    if (z == Zone::Small) return smallCells_;
    return largeCells_;
}

const std::vector<GlyphAtlas::Entry>& GlyphAtlas::poolFor(Zone z) const {
    if (z == Zone::Tiny) return tinyCells_;
    if (z == Zone::Small) return smallCells_;
    return largeCells_;
}

int GlyphAtlas::capacityFor(Zone z) {
    if (z == Zone::Tiny) return kTinyCapacity;
    if (z == Zone::Small) return kSmallCapacity;
    return kLargeCapacity;
}

void GlyphAtlas::beginFrame() {
    frameActive_ = true;
    ++frame_;
}

void GlyphAtlas::endFrame() { frameActive_ = false; }

const GlyphCell* GlyphAtlas::find(const GlyphKey& key) {
    const auto it = index_.find(key);
    if (it == index_.end()) return nullptr;
    Entry& entry = poolFor(it->second.zone)[(std::size_t)it->second.slot];
    entry.used = ++tick_;
    if (frameActive_) entry.frame = frame_;
    return &entry.cell;
}

int GlyphAtlas::leastRecentlyUsed(Zone z) const {
    const std::vector<Entry>& pool = poolFor(z);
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
    dirtyHistory_.push_back(DirtySpan{revision_, 0, sheet_.height, true});
    if (dirtyHistory_.size() > 128) dirtyHistory_.erase(dirtyHistory_.begin());
}

bool GlyphAtlas::dirtyRowsSince(unsigned sinceRev, int& y0, int& y1) const {
    if (sinceRev == revision_) {
        y0 = y1 = 0;
        return true;
    }
    if (dirtyHistory_.empty() || sinceRev < dirtyHistory_.front().rev - 1) return false;
    int lo = sheet_.height;
    int hi = 0;
    bool any = false;
    for (const DirtySpan& s : dirtyHistory_) {
        if (s.rev <= sinceRev) continue;
        if (s.full) return false;
        lo = std::min(lo, s.y0);
        hi = std::max(hi, s.y1);
        any = true;
    }
    if (!any || hi <= lo) return false;
    y0 = std::clamp(lo, 0, sheet_.height);
    y1 = std::clamp(hi, y0, sheet_.height);
    return y1 > y0;
}

int GlyphAtlas::acquireSlot(const GlyphKey& key, Zone z) {
    std::vector<Entry>& pool = poolFor(z);
    const int cap = capacityFor(z);
    const auto it = index_.find(key);
    if (it != index_.end()) {
        if (it->second.zone == z) return it->second.slot;
        index_.erase(it);
    }
    int slot = 0;
    if ((int)pool.size() < cap) {
        slot = (int)pool.size();
        pool.push_back(Entry{});
    } else {
        slot = leastRecentlyUsed(z);
        if (slot < 0) return -1;
        index_.erase(pool[(std::size_t)slot].key);
        ++evictionRevision_;
    }
    Entry& entry = pool[(std::size_t)slot];
    entry.key = key;
    entry.frame = frameActive_ ? frame_ : 0;
    entry.zone = z;
    index_[key] = SlotRef{z, slot};
    if (z == Zone::Large) {
        growSheet(kLargeZoneY + (slot / kColumns + 1) * kCellSize);
    } else if (z == Zone::Small) {
        growSheet(kSmallZoneY + (slot / kSmallColumns + 1) * kSmallCellSize);
    } else {
        growSheet((slot / kTinyColumns + 1) * kTinyCellSize);
    }
    return slot;
}

const GlyphCell* GlyphAtlas::insert(const GlyphKey& key, int w, int h, int bearingX, int bearingY,
                                    int advance, const std::uint8_t* pixels, int pitch) {
    if (w < 0 || h < 0 || w > kCellSize || h > kCellSize) return nullptr;
    if (w > 0 && h > 0 && pixels == nullptr) return nullptr;

    Zone z = (w > kSmallCellSize || h > kSmallCellSize)
                 ? Zone::Large
                 : ((w > kTinyCellSize || h > kTinyCellSize) ? Zone::Small : Zone::Tiny);
    if (index_.find(key) == index_.end()) {
        // Spill into the next larger zone before evicting if a smaller zone is full.
        if (z == Zone::Tiny && (int)tinyCells_.size() >= kTinyCapacity) {
            if ((int)smallCells_.size() < kSmallCapacity) z = Zone::Small;
            else if ((int)largeCells_.size() < kLargeCapacity) z = Zone::Large;
        } else if (z == Zone::Small && (int)smallCells_.size() >= kSmallCapacity &&
                   (int)largeCells_.size() < kLargeCapacity) {
            z = Zone::Large;
        }
    }
    int slot = acquireSlot(key, z);
    if (slot < 0 && z == Zone::Tiny) {
        z = Zone::Small;
        slot = acquireSlot(key, z);
    }
    if (slot < 0 && z == Zone::Small) {
        z = Zone::Large;
        slot = acquireSlot(key, z);
    }
    if (slot < 0) return nullptr;
    Entry& entry = poolFor(z)[(std::size_t)slot];
    const int cellX = (z == Zone::Large)   ? (slot % kColumns) * kCellSize
                      : (z == Zone::Small) ? (slot % kSmallColumns) * kSmallCellSize
                                           : (slot % kTinyColumns) * kTinyCellSize;
    const int cellY = (z == Zone::Large)   ? kLargeZoneY + (slot / kColumns) * kCellSize
                      : (z == Zone::Small) ? kSmallZoneY + (slot / kSmallColumns) * kSmallCellSize
                                           : (slot / kTinyColumns) * kTinyCellSize;
    const int cellDim = (z == Zone::Large) ? kCellSize
                        : (z == Zone::Small) ? kSmallCellSize
                                             : kTinyCellSize;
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
    dirtyHistory_.push_back(DirtySpan{revision_, cellY, std::min(sheet_.height, cellY + cellDim), false});
    if (dirtyHistory_.size() > 128) dirtyHistory_.erase(dirtyHistory_.begin());
    return &entry.cell;
}

void GlyphAtlas::reserveFullSheet() { growSheet(kSheetWidth); }

void GlyphAtlas::clear() {
    tinyCells_.clear();
    smallCells_.clear();
    largeCells_.clear();
    index_.clear();
    sheet_.height = 0;
    sheet_.pixels.clear();
    tick_ = 0;
    frameActive_ = false;
    ++revision_;
    ++evictionRevision_;
    dirtyHistory_.clear();
}

} // namespace ui
