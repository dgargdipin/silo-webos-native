#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "media/json_store.hpp"
#include "media/media_source.hpp"

namespace media {

// What one source mutation did, as the store that owns it reports it. Never a
// bool: the viewer and the debug API must be able to tell "nothing changed"
// from "in memory only" from "on disk" from "the rename may have landed".
enum class SourceOutcome {
    Rejected,            // refused or failed before the destination changed
    SessionOnly,         // applied in memory; nothing durable was written
    Applied,             // written and durable
    DurabilityUncertain, // the rename may have landed; its barrier failed
};
const char* sourceOutcomeName(SourceOutcome outcome);

// Opaque identity of a saved link: a digest of the exact URI it was saved as, so
// two links that render identically (a signed URL redacts its query) remain
// distinguishable. It is derived, not random, so a legacy file without ids
// migrates to the same ids the running build would assign.
std::string sourceIdFor(const std::string& uri);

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
    // Replaces the file. Ok only when every step of the atomic write landed;
    // DurabilityUncertain means the destination may already hold this model,
    // so the caller re-reads it instead of keeping an older view.
    StoreWrite save(const std::string& path);

    // Outcome of the last load(); Ok and Absent both mean the in-memory list is
    // trustworthy.
    StoreStatus status() const { return status_; }
    bool needsReset() const { return needsReset_; }
    void reset();

    // Probes the URI; rejects unsupported or unavailable sources, duplicates
    // and overflow. Returns false with a reason.
    bool add(const std::string& uri, std::string& error);
    bool remove(const std::string& uri);
    // Remove by opaque stable source id (a digest of the exact URI), never by
    // row index or a redacted label.
    bool removeById(const std::string& sourceId);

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
