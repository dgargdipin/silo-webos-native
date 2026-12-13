#pragma once

#include <string>
#include <vector>

#include "media/media_source.hpp"

namespace media {

// Registered media sources (local files, HTTP(S) URLs) plus the focus
// selection used by the Sources screen. Persisted as a small JSON file.
class SourcesModel {
public:
    bool load(const std::string& path, std::string& error);
    bool save(const std::string& path, std::string& error) const;

    // Probes the URI; rejects unsupported or unavailable sources and
    // duplicates. Returns false with a reason.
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
};

} // namespace media
