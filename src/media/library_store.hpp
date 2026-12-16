#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "media/direct_play_binding.hpp"
#include "media/json_store.hpp"
#include "media/media_source.hpp" // IdentityStrength

namespace media {

// Stable media identity for a source. This is deliberately NOT the URL: local
// files are identified by canonical path + size + mtime, so a replaced file is
// a different version; network sources must supply their own stable id because
// signed URLs expire. Returns "" when no stable identity could be observed —
// callers must not invent one.
std::string mediaIdentity(const std::string& sourceUri, const std::string& networkId = {});

// One resumable media version. `id` is the stable identity from mediaIdentity()
// and `sourceUri` the playable URI; they are stored separately on purpose.
// `identityStrength` says which evidence `id` is worth: a verified entry may
// retire a resume point on completion, an uncertain one only ever offers it.
// Progress is only ever written from observed presentation timestamps.
struct LibraryEntry {
    std::string id;
    std::string title;
    // The redacted delivery path, for display only: it is NOT identity (two
    // signed links redact to the same text), so it never selects a source.
    std::string sourceUri;
    // The saved link this progress belongs to (MediaSource::sourceId). Empty for
    // a record written before ids existed; such a record is never guessed onto
    // a source.
    std::string sourceId;
    IdentityStrength identityStrength = IdentityStrength::Verified;
    int64_t positionNs = 0;
    int64_t durationNs = 0;
    bool watched = false;
    int64_t updatedAtMs = 0;
    // Set when reading a record whose bounds were impossible (position beyond a
    // stale duration): the bound is dropped and the position kept, so one bad
    // entry cannot make the whole library unreadable. Never serialized.
    bool repaired = false;
    // `repaired` is a load-time observation, not part of the stored value.
    bool operator==(const LibraryEntry& other) const {
        return id == other.id && title == other.title && sourceUri == other.sourceUri &&
               identityStrength == other.identityStrength && positionNs == other.positionNs &&
               durationNs == other.durationNs && watched == other.watched &&
               updatedAtMs == other.updatedAtMs;
    }
};

// A resumable checkpoint: only reported for entries with an observed position.
struct Checkpoint {
    int64_t positionNs = 0;
    int64_t durationNs = 0;
    bool operator==(const Checkpoint&) const = default;
};

// Which track chooser a saved preference belongs to.
enum class TrackKind { Audio, Subtitle };
const char* trackKindName(TrackKind kind);
std::optional<TrackKind> parseTrackKind(std::string_view name);

// One local-only profile scope: a combined server/account/profile id would be
// supplied by the profile owner, and no-profile never wildcard-matches one.
inline constexpr const char* kLocalProfileScope = "local-only";

// One proven audio/subtitle choice, remembered for one edition: the saved
// link's opaque sourceId plus the media identity the probe proved. A numeric
// stream index is never stored or used as a key, so reordered streams in the
// same edition still resolve, and a different release never inherits a choice.
// `explicitOff` is a subtitle choice in its own right, distinct from no
// preference at all. `stableTrackId`, `channelLayout` and `titleHint` stay
// empty when the probe did not supply them.
struct TrackPreference {
    std::string profileScope = kLocalProfileScope;
    std::string mediaId;
    std::string sourceId;
    IdentityStrength identityStrength = IdentityStrength::Unknown;
    TrackKind kind = TrackKind::Audio;
    std::string stableTrackId;
    std::string language;
    std::string codec;
    std::string channelLayout;
    std::string titleHint;
    bool explicitOff = false;
    uint64_t selectionRevision = 0;
    // P0-9 subtitle controls for this profile/edition. Defaults are the
    // built-in style; Reset writes them back while keeping the track fields.
    // Stored in the same preference sidecar; old builds ignore the extra keys.
    int subtitleDelayMs = 0;
    int subtitleSizeIndex = 1;
    int subtitleOffset = 0;     // 0 Bottom, 1 Lower third, 2 Top
    int subtitleBackground = 1; // 0 Box, 1 Shadow, 2 None
    bool operator==(const TrackPreference&) const = default;
};

// Minimal persistent library: sources, resume positions and recent playback.
// JSON-backed until the first open/play/stop flow justifies SQLite.
class LibraryStore {
public:
    // Missing file = empty library (not an error). An unreadable, corrupt or
    // schema-invalid file is an explicit error and blocks save() until
    // reset(), so a bad store is never replaced by an empty one.
    bool load(const std::string& path, std::string& error);
    bool save(const std::string& path, std::string& error);
    // Track preferences live in their own versioned document, separate from
    // links/progress so a downgrade-safe legacy writer or a corrupt preference
    // file can never block or erase the library. loadPreferences() on an
    // existing file replaces the in-memory list; Absent is not an error and
    // leaves any embedded legacy preferences loaded by load() in place for
    // idempotent migration. Corrupt/invalid sidecars refuse save until reset.
    bool loadPreferences(const std::string& path, std::string& error);
    bool savePreferences(const std::string& path, std::string& error);
    StoreStatus preferencesStatus() const { return preferencesStatus_; }
    bool preferencesNeedReset() const { return preferencesNeedsReset_; }
    void resetPreferences();
    void replacePreferences(std::vector<TrackPreference> preferences);

    // Durable Ether direct-play pinned selectors live in their own versioned
    // sidecar (direct_play_pins.json), separate from library/progress and
    // preferences. Only the exact-pinned selector + stable display metadata is
    // stored: never a media URL, renewal handle, bearer token or grant id. A
    // corrupt/invalid sidecar blocks only pin writes until resetPins(); links,
    // progress and preferences remain usable. Absent is not an error.
    bool loadPins(const std::string& path, std::string& error);
    bool savePins(const std::string& path, std::string& error);
    StoreStatus pinsStatus() const { return pinsStatus_; }
    bool pinsNeedReset() const { return pinsNeedsReset_; }
    void resetPins();
    void replacePins(std::vector<DirectPlayPin> pins);
    // Inserts or replaces one pin keyed by (scope, item, edition, representation).
    bool recordPin(const DirectPlayPin& pin);
    // Latest pin for a scope+item, optionally restricted to one edition and
    // representation. Never crosses scope keys (profile isolation).
    const DirectPlayPin* findPin(const std::string& scopeKey, const std::string& itemId,
                                 const std::string& editionId = {},
                                 const std::string& representationId = {}) const;
    const DirectPlayPin* findPinByIdentityKey(const std::string& identityKey) const;
    const std::vector<DirectPlayPin>& pins() const { return pins_; }

    // Outcome of the last load(); Ok and Absent both mean the in-memory store
    // is trustworthy.
    StoreStatus status() const { return status_; }
    // True when load() failed: saves are refused until reset().
    bool needsReset() const { return needsReset_; }
    void reset(); // explicitly discard an unreadable store
    void resetEntries(); // discard only links/progress, keep preferences

    // Clamps to [0, effective duration]. An observed position always wins; a
    // negative `positionNs` means "not observed" and leaves an existing resume
    // point alone. A non-positive `durationNs` means unknown and the entry's
    // known duration is used for clamping instead. An uncertain identity may
    // store the position it observed but never changes `watched`: weak evidence
    // cannot retire watched state, and does not reopen it either.
    void recordProgress(const std::string& id, const std::string& title,
                        const std::string& sourceUri, IdentityStrength identityStrength,
                        int64_t positionNs, int64_t durationNs, int64_t nowMs,
                        const std::string& sourceId = {});
    // Natural completion. Upserts, so a first play that ends before any
    // checkpoint still records the item, and always retires the resume point,
    // so a completion dominates an earlier checkpoint for the same id.
    void recordCompletion(const std::string& id, const std::string& title,
                          const std::string& sourceUri, int64_t durationNs, int64_t nowMs,
                          const std::string& sourceId = {});
    const LibraryEntry* find(const std::string& id) const;
    // Upserts one proven selection for (profileScope, mediaId, sourceId, kind).
    // Returns false without changing anything when the record cannot identify
    // a track or its edition. An empty explicitOff is only meaningful for
    // subtitles.
    bool recordPreference(const TrackPreference& preference);
    const TrackPreference* findPreference(
        const std::string& mediaId, const std::string& sourceId, TrackKind kind,
        const std::string& profileScope = kLocalProfileScope) const;
    const std::vector<TrackPreference>& preferences() const { return preferences_; }
    // Resume checkpoint for `id`; absent when unknown, retired or at zero.
    std::optional<Checkpoint> checkpoint(const std::string& id) const;
    // Most recent unfinished items, newest first (Continue Watching).
    std::vector<LibraryEntry> recent(std::size_t limit) const;
    std::size_t size() const { return entries_.size(); }
    const std::vector<LibraryEntry>& entries() const { return entries_; }

private:
    std::vector<LibraryEntry> entries_;
    std::vector<TrackPreference> preferences_;
    std::vector<DirectPlayPin> pins_;
    StoreStatus status_ = StoreStatus::Absent;
    StoreStatus preferencesStatus_ = StoreStatus::Absent;
    StoreStatus pinsStatus_ = StoreStatus::Absent;
    bool needsReset_ = false;
    bool preferencesNeedsReset_ = false;
    bool pinsNeedsReset_ = false;
    // True only while legacy embedded preferences loaded from library.json
    // have not yet been written to their sidecar; save() then keeps that
    // legacy field so a failed migration cannot lose them on the next write.
    bool legacyPreferencesUnmigrated_ = false;
};

} // namespace media
