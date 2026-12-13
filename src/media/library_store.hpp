#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace media {

// One resumable media version. `id` is the stable media/version identity;
// progress is only ever written from observed presentation timestamps.
struct LibraryEntry {
    std::string id;
    std::string title;
    std::string sourceUri;
    int64_t positionNs = 0;
    int64_t durationNs = 0;
    bool watched = false;
    int64_t updatedAtMs = 0;
    bool operator==(const LibraryEntry&) const = default;
};

// Minimal persistent library: sources, resume positions and recent playback.
// JSON-backed until the first open/play/stop flow justifies SQLite.
class LibraryStore {
public:
    // Missing file = empty library (not an error). Corrupt file = empty
    // library plus a non-empty error, so callers can surface it honestly.
    bool load(const std::string& path, std::string& error);
    bool save(const std::string& path, std::string& error) const;

    // Clamps to [0, duration] and never moves a resume point backwards for
    // the same id unless the new position is explicitly later content.
    void recordProgress(const std::string& id, const std::string& title,
                        const std::string& sourceUri, int64_t positionNs,
                        int64_t durationNs, int64_t nowMs);
    // Natural completion retires the resume point.
    void markWatched(const std::string& id, int64_t nowMs);
    const LibraryEntry* find(const std::string& id) const;
    // Most recent unfinished items, newest first (Continue Watching).
    std::vector<LibraryEntry> recent(std::size_t limit) const;
    std::size_t size() const { return entries_.size(); }
    const std::vector<LibraryEntry>& entries() const { return entries_; }

private:
    std::vector<LibraryEntry> entries_;
};

} // namespace media
