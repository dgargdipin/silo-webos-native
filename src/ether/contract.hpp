#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

// The subset of Ether's Silo HTTP contract (internal/frontends/silo) the
// native client uses, with strict validation: a document that does not carry
// every field below is refused here, never silently degraded at playback
// time. See docs/ether/api.md for the file:line source of each field.
namespace ether {

enum class ContractError {
    Ok,
    Malformed,         // body is not a JSON object
    MissingField,      // a required field is absent
    WrongType,         // a field is present with the wrong JSON type
    UnsupportedVersion, // a revision/protocol the client does not implement
    NotOriginalQuality, // a plan that does not deliver the original file bytes
};

const char* contractErrorName(ContractError error);

template <typename T>
struct Parsed {
    ContractError error = ContractError::Ok;
    std::string detail; // why the document was refused; empty when Ok
    T value{};

    bool ok() const { return error == ContractError::Ok; }
    explicit operator bool() const { return ok(); }
};

// POST /api/v2/auth/login, and the tokens of an approved device poll.
struct AuthUser {
    std::string id;
    std::string username;
    std::string email;
    std::string role;
    bool downloadAllowed = false;
    bool passwordChangeRequired = false;
};

struct AuthSession {
    std::string accessToken;
    std::string refreshToken;
    std::string tokenType = "Bearer";
    int64_t expiresInSeconds = 0;
    AuthUser user;
};

// GET /api/v2/home/capabilities (api.md §5.1): advertised row limits.
struct HomeCapabilities {
    std::string state;
    bool allowed = false;
    int sectionItemLimitMax = 0;
    int rowItemLimitMax = 0;
    int includeItemsMax = 0;
    bool collectionRows = false;
};

// GET /api/v2/playback/capabilities.
struct PlaybackCapabilities {
    std::string revision; // "ether-playback-v3"
    std::string state;
    bool allowed = false;
    std::string installationId;
    std::vector<int> protocolVersions;
    std::vector<std::string> features;
    std::vector<std::string> deliveries;
    // Additive optional direct_play_grants: {revision: <int>}. Absent for
    // legacy servers; present with revision != 1 means grants are unsupported,
    // never a reason to fall back to playback/start.
    std::optional<int64_t> directPlayGrantsRevision;

    // True only when the complete frozen v1 grant negotiation is present:
    // ether-playback-v3, allowed, installation identity, protocol 3,
    // ether_direct_play_grants_v1 and direct_play_grants.revision == 1.
    bool supportsDirectPlayGrants() const;
};

// One external or catalogue rating badge from Ether ("imdb", "rt_critic",
// "rt_audience", "mal", "anilist", "tmdb", "metacritic", "letterboxd").
struct RatingBadge {
    std::string source;
    std::string name;
    std::string display;
    double score = 0; // 0..100 normalized
};

// One card of a Home or library row.
struct TitleCard {
    std::string contentId;
    std::string title;
    std::string type; // movie, series, season, episode
    std::string overview;
    int year = 0;
    int runtimeMinutes = 0;
    std::string playContentId;
    std::string posterUrl;
    std::string backdropUrl;
    std::string logoUrl;
    std::string stillUrl;
    // Optional rich metadata (P0-5). Absent members read as empty/zero; a
    // present member of the wrong JSON type refuses the whole document.
    std::string seriesId;
    std::string seriesTitle;
    int seasonNumber = 0;
    int episodeNumber = 0;
    std::vector<std::string> genres;
    std::string contentRating;
    double ratingImdb = 0;
    double ratingTmdb = 0;
    int ratingRtCritic = 0;
    int ratingRtAudience = 0;
    double ratingMal = 0;
    int ratingAnilist = 0;
    std::vector<RatingBadge> ratings;
    std::string itemSource;
    std::vector<std::string> overlaySummary;
    std::string progressUpdatedAt;
    bool played = false;
    bool inProgress = false;
    double positionSeconds = 0;
    double durationSeconds = 0;
};

struct HomeSection {
    std::string id;
    std::string title;
    std::string sectionType;
    bool featured = false;
    int itemLimit = 0;
    int totalCount = 0;
    bool hasMore = false;
    std::vector<TitleCard> items;
};

// GET /api/v2/home/sections.
struct HomePage {
    std::vector<HomeSection> sections;
};

// One playable file of an item: its file_id is the input of playback/start.
struct MediaVersion {
    std::string fileId;
    std::string resolution;
    std::string videoCodec;
    std::string audioCodec;
    std::string container;
    std::string fileName;
    bool hdr = false;
    int64_t durationSeconds = 0;
    int64_t fileSize = 0;
    int bitrateKbps = 0;
    // Unresolved logical slot rows emitted by ether-strict (5b31d65bea) cannot
    // be bound as explicit direct-play files; auto_slot identifies logical Auto.
    bool placeholder = false;
    bool autoSlot = false;
    bool isPack = false;
    std::string packLabel;
    int64_t packSizeBytes = 0;
    std::string qualityLabel;
    std::string releaseName;
    std::string dynamicRange;
};

// One child row from GET /api/v2/catalog/series/{id}/seasons or
// GET /api/v2/catalog/series/{id}/seasons/{season}/episodes.
struct SeriesChild {
    std::string contentId;
    std::string playContentId;
    std::string title;
    std::string type; // "season" or "episode"
    std::string overview;
    int year = 0;
    int seasonNumber = 0;
    int episodeNumber = 0;
    int episodeCount = 0;
    int runtimeMinutes = 0;
    bool isSpecials = false;
    std::string posterUrl;
    std::string backdropUrl;
    std::string stillUrl;
    bool played = false;
    bool inProgress = false;
    double positionSeconds = 0;
    double durationSeconds = 0;
};

// One skip/chapter marker segment from Ether (e.g. TheIntroDB intro/recap/credits).
struct SkipMarker {
    std::string kind; // "intro", "recap", "credits", "preview"
    double startSeconds = 0.0;
    double endSeconds = 0.0;
};

// GET /api/v2/catalog/items/{id} (and /api/v2/watch/{id}).
struct ItemDetail {
    std::string contentId;
    std::string title;
    std::string type;
    std::string overview;
    std::string backdropUrl;
    std::string logoUrl;
    std::string seriesId;
    std::string seriesTitle;
    int seasonNumber = 0;
    int episodeNumber = 0;
    int year = 0;
    int runtimeMinutes = 0;
    std::vector<std::string> genres;
    std::string contentRating;
    std::string releaseDate;
    double ratingImdb = 0;
    double ratingTmdb = 0;
    int ratingRtCritic = 0;
    int ratingRtAudience = 0;
    double ratingMal = 0;
    int ratingAnilist = 0;
    std::vector<RatingBadge> ratings;
    std::vector<SkipMarker> markers;
    std::vector<MediaVersion> versions;
    bool played = false;
    bool inProgress = false;
    double positionSeconds = 0;
    std::string lastFileId;
};

struct StreamEndpoint {
    std::string url; // server-relative, e.g. /api/v2/stream/{session}
    std::string protocol; // "http_progressive" for an original file
    std::string container;
    std::string mimeType;
    std::map<std::string, std::string> headers;
};

struct Timeline {
    double sourceStartSeconds = 0;
    double streamOriginSeconds = 0;
    double playerStartSeconds = 0;
    double timelineOffsetSeconds = 0;
    bool canSeekAnywhere = false;
    std::string seekRestoration;
};

// POST /api/v2/playback/start, accepted only when it delivers the original
// file (delivery "original_http"). A remux or transcode answer is refused.
struct PlaybackPlan {
    std::string outcome; // "playable"
    int protocolVersion = 0;
    std::string sessionId;
    std::string planId;
    // §6.3 makes plan_attempt_key the plan's own id; a different key means the
    // answer belongs to another attempt.
    std::string planAttemptKey;
    std::string delivery;
    StreamEndpoint stream;
    Timeline timeline;
    std::string decisionReason;
    // §6.3: the ids the plan echoes and the file its source carries. They are
    // echoes of the request, not proof of the release actually served.
    std::string requestedMediaFileId;
    std::string effectiveMediaFileId;
    std::string sourceMediaFileId;
    // §6.3: selected_tracks.audio.id is "file:<file_id>:audio:<index>"; the
    // player needs the selection to check it against the stream it opens.
    std::string audioTrackId;
    int audioTrackIndex = -1;
    std::string subtitleMode; // off, burn_in, render, convert
    std::string subtitleTrackId;
};

// POST /api/v2/playback/{session}/progress.
struct ProgressAck {
    std::string outcome; // applied, replayed, stale, stopped, conflict
    double positionSeconds = 0;
    uint64_t sequence = 0;
    bool isPaused = false;
    std::string stopId;
};

// application/problem+json error body.
struct ApiProblem {
    std::string type;
    std::string title;
    std::string detail;
    std::string instance;
    int status = 0;
};

struct UserLibrary {
    std::string id;
    std::string name;
    std::string type; // "movies", "series", "mixed"
    int sortOrder = 0;
};

struct CollectionSummary {
    std::string id;
    std::string title;
    std::string overview;
    std::string posterUrl;
    std::string backdropUrl;
    int itemCount = 0;
    std::string libraryId;
    std::string libraryName;
    bool personal = false;
};

Parsed<AuthSession> parseAuthSession(const std::string& body);
Parsed<HomeCapabilities> parseHomeCapabilities(const std::string& body);
Parsed<PlaybackCapabilities> parsePlaybackCapabilities(const std::string& body);
Parsed<HomePage> parseHomePage(const std::string& body);
Parsed<HomeSection> parseHomeSection(const std::string& body);
Parsed<TitleCard> parseTitleCard(const std::string& body);
Parsed<std::vector<UserLibrary>> parseUserLibraries(const std::string& body);
Parsed<std::vector<CollectionSummary>> parseServerCollections(const std::string& body);
Parsed<std::vector<CollectionSummary>> parsePersonalCollections(const std::string& body);
Parsed<std::vector<TitleCard>> parseCollectionItems(const std::string& body);
Parsed<ItemDetail> parseItemDetail(const std::string& body);
Parsed<std::vector<MediaVersion>> parseItemVersions(const std::string& body);
Parsed<std::vector<SeriesChild>> parseSeriesChildren(const std::string& body);
Parsed<PlaybackPlan> parseOriginalPlaybackPlan(const std::string& body);
Parsed<ProgressAck> parseProgressAck(const std::string& body);
Parsed<ApiProblem> parseApiProblem(const std::string& body);

} // namespace ether
