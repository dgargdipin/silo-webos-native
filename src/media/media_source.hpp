#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "media/redact.hpp"
#include "media/direct_play_binding.hpp"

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

namespace displayTitleDetail {

// A byte a viewer label may not carry: a control character a text engine must
// not draw, or the query/fragment syntax that would make a label read as a URL.
inline bool unsafe(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return true;
    return c == '?' || c == '#' || c == '&' || c == '=';
}

inline int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline std::string decode(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            const int hi = hexDigit(raw[i + 1]);
            const int lo = hexDigit(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

// Unsafe bytes become one separating space, runs collapse and the result is
// bounded. A cut never splits a UTF-8 sequence, so the label stays drawable.
inline std::string clean(std::string_view raw, bool queryLabel = false, bool filePath = false) {
    // A decoded label can carry a nested locator: absolute, relative, or just
    // a filename with a query. Strip the entire suffix before treating any of
    // its delimiters as readable spaces. Keep the original URI for transport.
    if (queryLabel) raw = raw.substr(0, raw.find_first_of("?#"));
    const auto scheme = raw.find("://");
    const bool hasAuthority = scheme != raw.npos || (queryLabel && raw.starts_with("//"));
    if (hasAuthority) {
        raw = raw.substr(0, raw.find_first_of("?#"));
        const auto authority = scheme != raw.npos ? scheme + 3 : 2;
        const auto path = raw.find('/', authority);
        if (path == raw.npos) return {}; // never label a bare authority/userinfo
        raw.remove_prefix(path + 1);
    }
    if (filePath || hasAuthority) {
        const auto separator = raw.find_last_of("/\\");
        if (separator != raw.npos) raw.remove_prefix(separator + 1);
    }
    constexpr std::size_t kMaxBytes = 120;
    std::string out;
    out.reserve(raw.size());
    bool pendingSpace = false;
    for (char c : raw) {
        if (unsafe(c)) {
            pendingSpace = !out.empty();
            continue;
        }
        if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(c);
    }
    // Keep valid UTF-8 intact. Replace malformed legacy filename bytes
    // so one label cannot prevent the entire progress file from saving.
    for (size_t i = 0; i < out.size();) {
        const auto c = static_cast<unsigned char>(out[i]);
        if (c < 128) { ++i; continue; }
        const size_t n = c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c <= 0xf4 ? 4 : 0;
        bool valid = n && i+n <= out.size();
        for (size_t j=1; valid && j<n; ++j) valid = (out[i+j] & 0xc0) == 0x80;
        if (valid) {
            const auto b = static_cast<unsigned char>(out[i+1]);
            valid = !(c == 0xe0 && b < 0xa0) && !(c == 0xed && b >= 0xa0) &&
                    !(c == 0xf0 && b < 0x90) && !(c == 0xf4 && b >= 0x90);
        }
        if (!valid) out[i++] = '_';
        else i += n;
    }
    if (out.size() > kMaxBytes) {
        std::size_t cut = kMaxBytes;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

} // namespace displayTitleDetail

// The viewer's label for a resource: the first allowlisted query parameter a
// catalogue uses to carry the file name (filename/file/name/title), otherwise
// the path basename, sanitised. Every other query value - the token included -
// is never read. A redacted value (all "***") is not a label: when nothing safe
// survives, the redacted URI itself is, so the transport form still has a word.
inline std::string displayTitle(std::string_view uri) {
    constexpr std::string_view kAllowlisted[] = {"filename", "file", "name", "title"};
    const auto usable = [](const std::string& text) {
        return !text.empty() && text.find_first_not_of('*') != std::string::npos;
    };
    if (const auto queryAt = uri.find('?'); queryAt != std::string_view::npos) {
        std::string_view query = uri.substr(queryAt + 1);
        query = query.substr(0, query.find('#'));
        std::size_t start = 0;
        while (start <= query.size()) {
            const auto amp = query.find('&', start);
            const std::string_view param =
                query.substr(start, amp == std::string_view::npos ? std::string_view::npos
                                                                 : amp - start);
            const auto eq = param.find('=');
            if (eq != std::string_view::npos) {
                const std::string_view name = param.substr(0, eq);
                for (std::string_view allowed : kAllowlisted) {
                    if (name != allowed) continue;
                    std::string title = displayTitleDetail::clean(
                        displayTitleDetail::decode(param.substr(eq + 1)), true,
                        name == "file" || name == "filename");
                    if (usable(title)) return title;
                    break;
                }
            }
            if (amp == std::string_view::npos) break;
            start = amp + 1;
        }
    }
    std::string_view path = uri;
    const auto schemeAt = uri.find("://");
    if (schemeAt != std::string_view::npos) path = uri.substr(schemeAt + 3);
    path = path.substr(0, path.find_first_of("?#"));
    const auto slash = path.find('/');
    // A scheme with no path ("https://host") has no basename to show.
    if (schemeAt == std::string_view::npos || slash != std::string_view::npos) {
        const auto last = path.rfind('/');
        const std::string title = displayTitleDetail::clean(displayTitleDetail::decode(
            last == std::string_view::npos ? path : path.substr(last + 1)));
        if (usable(title)) return title;
    }
    return redactUri(uri);
}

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
    // Opaque, stable identity of this saved link. Two links that render the same
    // (a signed URL redacts to "?id=***") still carry different ids, so a saved
    // position resolves to the release that was actually watched. Derived from
    // the full URI, never displayed, never a substitute for byte identity.
    std::string sourceId;
    // Present only for an Ether direct-play grant resolved for this attempt.
    // Its private transport fields (media URL, validator, renewal handle) are
    // in-memory capabilities: never display, log, persist or publish them.
    std::optional<DirectPlayBinding> directPlay;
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
