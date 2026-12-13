#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "media/json_store.hpp"
#include "media/media_source.hpp"

namespace media {

// Registered media sources (local files, HTTP(S) URLs) plus the focus
// selection used by the Sources screen. Persisted as a small JSON file.
class SourcesModel {
public:
    // A bounded list: every entry is probed and rendered, so an unbounded file
    // is a denial of service, not a feature.
    static constexpr std::size_t kMaxSources = 256;

    // Missing file = empty list (not an error). An unreadable, corrupt or
    // schema-invalid file is an explicit error and blocks save() until reset().
    bool load(const std::string& path, std::string& error);
    bool save(const std::string& path, std::string& error);

    // Outcome of the last load(); Ok and Absent both mean the in-memory list is
    // trustworthy.
    StoreStatus status() const { return status_; }
    bool needsReset() const { return needsReset_; }
    void reset();

    // Probes the URI; rejects unsupported or unavailable sources, duplicates
    // and overflow. Returns false with a reason.
    bool add(const std::string& uri, std::string& error);
    bool remove(const std::string& uri);

    const std::vector<MediaSource>& sources() const { return sources_; }
    int selectedIndex() const { return selected_; }
    const MediaSource* selected() const;
    void select(int index);          // clamped, -1 allowed for empty
    void moveSelection(int delta);    // clamped to the list

private:
    std::vector<MediaSource> sources_;
    int selected_ = -1;
    StoreStatus status_ = StoreStatus::Absent;
    bool needsReset_ = false;
};

} // namespace media
