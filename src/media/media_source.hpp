#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace media {

// Where a media resource comes from. Ether is optional: independent
// playback must never require it.
enum class SourceType { LocalFile, Http, Ether };

struct MediaSource {
    std::string uri;
    SourceType type = SourceType::LocalFile;
    bool available = false;
    bool operator==(const MediaSource&) const = default;
};

// Stable identity plus display metadata; a version is one MediaSource.
struct MediaItem {
    std::string id;
    std::string title;
    std::vector<MediaSource> sources;
    int64_t durationNs = 0;
};

// What the player is asked to do with a resolved resource.
struct PlaybackRequest {
    MediaSource source;
    int64_t startPositionNs = 0; // resume point
    bool preferPassthrough = true;
    // Exported Wayland window the pipeline renders into ("" = not ready).
    std::string windowId;
};

// Resolve an item into an accessible playback resource. Network
// availability is established when the resource is opened, not by a
// synchronous probe here; local files are checked on the filesystem.
class SourceResolver {
public:
    static SourceType classify(std::string_view uri);
    static bool supported(SourceType type);
    static const char* typeName(SourceType type);
    // Classify + check local accessibility (existence/readability).
    static MediaSource probe(const std::string& uri);
    // First available, supported source in declared order.
    static std::optional<MediaSource> resolve(const MediaItem& item);
};

} // namespace media
