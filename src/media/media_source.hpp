#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace media {

// How much the observed evidence proves about the bytes behind a resource. Only
// a strong validator (or a local file's own canonical path + size + mtime)
// proves a DURABLE MEDIA IDENTITY; a total length observed on one locator is
// weak evidence, which may support an explicitly identified uncertain resume
// offer under the owner's link policy and nothing else: it never becomes a
// verified identity and never authorizes substitution.
enum class IdentityStrength {
    Unknown,   // nothing usable was observed
    Uncertain, // locator and length only: bytes of that length look the same
    Verified,  // a strong validator (or the file itself) proved these bytes
};

// The word a stored record and /state publish for a strength.
const char* identityStrengthName(IdentityStrength strength);
// The inverse, for a stored record. nullopt for a word this build does not
// know, so an unreadable claim is refused instead of guessed.
std::optional<IdentityStrength> parseIdentityStrength(std::string_view name);

// Where a media resource comes from. Ether is optional: independent
// playback must never require it. Unknown is a rejected scheme, never a
// local path guess.
enum class SourceType { LocalFile, Http, Ether, Unknown };

struct MediaSource {
    // Delivery URI. Not identity: it may expire, redirect or be re-signed.
    std::string uri;
    SourceType type = SourceType::LocalFile;
    bool available = false;
    // Stable identity of this cut/version inside its item.
    std::string versionId;
    // Identity of the delivered bytes, separate from the URI. Local files:
    // canonical path + size + mtime. Network resources: empty, because an
    // unopened resource has no observed identity yet (unknown stays unknown).
    std::string resourceIdentity;
    // Deadline of a time-limited URI (presigned HTTP), in Unix-epoch
    // nanoseconds; 0 = no deadline.
    int64_t expiresAtNs = 0;
    bool operator==(const MediaSource&) const = default;
};

// Stable item identity plus display metadata; a version (a distinct cut) is
// one MediaSource. id is identity and is never a URL.
struct MediaItem {
    std::string id;
    std::string title;
    std::vector<MediaSource> sources;
    int64_t durationNs = 0;
};

// One exact version of an item, resolved for playback. itemId + versionId is
// the stable progress identity; source.uri is only the current delivery path.
struct ResolvedVersion {
    std::string itemId;
    std::string versionId;
    MediaSource source;
};

// What the player is asked to do with a resolved resource.
struct PlaybackRequest {
    MediaSource source;
    std::string itemId;    // stable MediaItem identity
    std::string versionId; // exact version that was resolved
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
    // A URI whose scheme is lower case. Schemes are case-insensitive
    // (RFC 3986 3.1), so "HTTP://host/x" and "http://host/x" name the same
    // resource; transports are not all this tolerant, so the spelling is
    // normalised once, at the boundary where a link enters the app.
    static std::string normalizeScheme(std::string_view uri);
    static SourceType classify(std::string_view uri);
    static bool supported(SourceType type);
    static const char* typeName(SourceType type);
    // Classify + check local accessibility (existence/readability).
    static MediaSource probe(const std::string& uri);
    // Resolve exactly the requested version. Never substitutes another
    // version, never performs network discovery: unsupported, unavailable or
    // expired resources return nullopt with a redacted reason in `error`.
    static std::optional<ResolvedVersion> resolveExact(const MediaItem& item,
                                                       std::string_view versionId,
                                                       std::string& error);
};

} // namespace media
