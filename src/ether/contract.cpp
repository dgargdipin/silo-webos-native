#include "ether/contract.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace ether {
namespace {

using json = nlohmann::json;

// Collects the first refusal so a caller sees one precise reason.
struct Reader {
    ContractError error = ContractError::Ok;
    std::string detail;

    bool failed() const { return error != ContractError::Ok; }
    void fail(ContractError kind, std::string why) {
        if (!failed()) {
            error = std::move(kind);
            detail = std::move(why);
        }
    }
};

std::string quoted(const char* name) { return std::string("\"") + name + "\""; }

const json* member(Reader& r, const json& obj, const char* name) {
    if (!obj.is_object()) {
        r.fail(ContractError::WrongType, std::string("expected an object holding ") + quoted(name));
        return nullptr;
    }
    const auto it = obj.find(name);
    if (it == obj.end()) {
        r.fail(ContractError::MissingField, "missing " + quoted(name));
        return nullptr;
    }
    return &*it;
}

// Optional members: absent means "not sent", and that is not an error.
const json* optionalMember(const json& obj, const char* name) {
    if (!obj.is_object()) {
        return nullptr;
    }
    const auto it = obj.find(name);
    return it == obj.end() ? nullptr : &*it;
}

std::string needString(Reader& r, const json& obj, const char* name, bool nonEmpty = true) {
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return {};
    }
    if (!v->is_string()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not a string");
        return {};
    }
    std::string out = v->get<std::string>();
    if (nonEmpty && out.empty()) {
        r.fail(ContractError::MissingField, quoted(name) + " is empty");
        return {};
    }
    return out;
}

int needInt(Reader& r, const json& obj, const char* name) {
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return 0;
    }
    if (!v->is_number_integer()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not an integer");
        return 0;
    }
    return v->get<int>();
}

double needDouble(Reader& r, const json& obj, const char* name) {
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return 0;
    }
    if (!v->is_number()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not a number");
        return 0;
    }
    return v->get<double>();
}

bool needBool(Reader& r, const json& obj, const char* name) {
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return false;
    }
    if (!v->is_boolean()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not a boolean");
        return false;
    }
    return v->get<bool>();
}

std::vector<std::string> needStringArray(Reader& r, const json& obj, const char* name) {
    std::vector<std::string> out;
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return out;
    }
    if (!v->is_array()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not an array");
        return out;
    }
    for (const json& entry : *v) {
        if (!entry.is_string()) {
            r.fail(ContractError::WrongType, quoted(name) + " holds a non-string entry");
            return {};
        }
        out.push_back(entry.get<std::string>());
    }
    return out;
}

const json& needObject(Reader& r, const json& obj, const char* name) {
    static const json kEmpty = json::object();
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return kEmpty;
    }
    if (!v->is_object()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not an object");
        return kEmpty;
    }
    return *v;
}

double optionalDouble(const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    return v != nullptr && v->is_number() ? v->get<double>() : 0.0;
}

bool optionalBool(const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    return v != nullptr && v->is_boolean() && v->get<bool>();
}

// §6.3 reports the source-offer ids as strings; an integer is read as the same
// number rather than refused.
std::string needId(Reader& r, const json& obj, const char* name) {
    const json* v = member(r, obj, name);
    if (v == nullptr) {
        return {};
    }
    if (v->is_string()) {
        std::string out = v->get<std::string>();
        if (out.empty()) {
            r.fail(ContractError::MissingField, quoted(name) + " is empty");
        }
        return out;
    }
    if (v->is_number_integer()) {
        return std::to_string(v->get<long long>());
    }
    r.fail(ContractError::WrongType, quoted(name) + " is not a string or an integer id");
    return {};
}

std::string optionalString(const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    return v != nullptr && v->is_string() ? v->get<std::string>() : std::string();
}

// Strict optional members: absent is empty, but a present member of the wrong
// JSON type refuses the document (P0-5 contract rule).
std::string optString(Reader& r, const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return {};
    if (!v->is_string()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not a string");
        return {};
    }
    return v->get<std::string>();
}

int optInt(Reader& r, const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return 0;
    if (!v->is_number_integer()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not an integer");
        return 0;
    }
    return v->get<int>();
}

double optDouble(Reader& r, const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return 0.0;
    if (!v->is_number()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not a number");
        return 0.0;
    }
    return v->get<double>();
}

bool optBool(Reader& r, const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return false;
    if (!v->is_boolean()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not a boolean");
        return false;
    }
    return v->get<bool>();
}

std::vector<std::string> optStringArray(Reader& r, const json& obj, const char* name) {
    std::vector<std::string> out;
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return out;
    if (!v->is_array()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not an array");
        return out;
    }
    for (const json& entry : *v) {
        if (!entry.is_string()) {
            r.fail(ContractError::WrongType, quoted(name) + " holds a non-string entry");
            return {};
        }
        out.push_back(entry.get<std::string>());
    }
    return out;
}

const json* optObject(Reader& r, const json& obj, const char* name) {
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return nullptr;
    if (!v->is_object()) {
        r.fail(ContractError::WrongType, quoted(name) + " is not an object");
        return nullptr;
    }
    return v;
}

// overlay_summary is a read-only badge/metadata list. The server has shipped
// both an array of strings and a string-valued object; both are accepted and a
// wrong member type still refuses the document.
std::vector<std::string> optStringListOrObject(Reader& r, const json& obj, const char* name) {
    std::vector<std::string> out;
    const json* v = optionalMember(obj, name);
    if (v == nullptr) return out;
    if (v->is_array()) {
        for (const json& entry : *v) {
            if (!entry.is_string()) {
                r.fail(ContractError::WrongType, quoted(name) + " holds a non-string entry");
                return {};
            }
            out.push_back(entry.get<std::string>());
        }
        return out;
    }
    if (v->is_object()) {
        for (const auto& [key, value] : v->items()) {
            (void)key;
            if (!value.is_string()) {
                r.fail(ContractError::WrongType, quoted(name) + " holds a non-string value");
                return {};
            }
            out.push_back(value.get<std::string>());
        }
        return out;
    }
    r.fail(ContractError::WrongType, quoted(name) + " is not an array or object of strings");
    return {};
}

bool decode(Reader& r, const std::string& body, json& out) {
    out = json::parse(body, nullptr, false);
    if (out.is_discarded()) {
        r.fail(ContractError::Malformed, "body is not JSON");
        return false;
    }
    if (!out.is_object()) {
        r.fail(ContractError::Malformed, "body is not a JSON object");
        return false;
    }
    return true;
}

template <typename T>
Parsed<T> finish(const Reader& r, T value) {
    Parsed<T> out;
    out.error = r.error;
    out.detail = r.detail;
    out.value = std::move(value);
    return out;
}

std::string joinStrings(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& item : items) {
        if (!out.empty()) {
            out += ",";
        }
        out += item;
    }
    return out;
}

} // namespace

const char* contractErrorName(ContractError error) {
    switch (error) {
        case ContractError::Ok: return "ok";
        case ContractError::Malformed: return "malformed";
        case ContractError::MissingField: return "missing_field";
        case ContractError::WrongType: return "wrong_type";
        case ContractError::UnsupportedVersion: return "unsupported_version";
        case ContractError::NotOriginalQuality: return "not_original_quality";
    }
    return "unknown";
}

Parsed<AuthSession> parseAuthSession(const std::string& body) {
    Reader r;
    json doc;
    AuthSession out;
    if (decode(r, body, doc)) {
        out.accessToken = needString(r, doc, "access_token");
        out.refreshToken = needString(r, doc, "refresh_token");
        out.expiresInSeconds = needInt(r, doc, "expires_in");
        if (!r.failed() && out.expiresInSeconds <= 0) {
            r.fail(ContractError::WrongType, "\"expires_in\" is not a positive lifetime");
        }
        if (!r.failed()) {
            const json& user = needObject(r, doc, "user");
            out.user.id = needString(r, user, "id");
            out.user.username = needString(r, user, "username");
            out.user.email = optionalString(user, "email");
            out.user.role = needString(r, user, "role");
            out.user.downloadAllowed = optionalBool(user, "download_allowed");
            out.user.passwordChangeRequired = optionalBool(user, "password_change_required");
        }
    }
    return finish(r, std::move(out));
}

bool PlaybackCapabilities::supportsDirectPlayGrants() const {
    if (!allowed || installationId.empty() || revision != "ether-playback-v3") {
        return false;
    }
    if (std::find(protocolVersions.begin(), protocolVersions.end(), 3) == protocolVersions.end()) {
        return false;
    }
    if (std::find(features.begin(), features.end(), "ether_direct_play_grants_v1") == features.end()) {
        return false;
    }
    return directPlayGrantsRevision.has_value() && *directPlayGrantsRevision == 1;
}

Parsed<HomeCapabilities> parseHomeCapabilities(const std::string& body) {
    Reader r;
    json doc;
    HomeCapabilities out;
    if (decode(r, body, doc)) {
        out.state = optString(r, doc, "state");
        out.allowed = optBool(r, doc, "allowed");
        out.sectionItemLimitMax = optInt(r, doc, "section_item_limit_max");
        out.rowItemLimitMax = optInt(r, doc, "row_item_limit_max");
        out.includeItemsMax = optInt(r, doc, "include_items_max");
        out.collectionRows = optBool(r, doc, "collection_rows");
    }
    return finish(r, std::move(out));
}

Parsed<PlaybackCapabilities> parsePlaybackCapabilities(const std::string& body) {
    Reader r;
    json doc;
    PlaybackCapabilities out;
    if (decode(r, body, doc)) {
        out.revision = needString(r, doc, "revision");
        if (!r.failed() && out.revision != "ether-playback-v3") {
            r.fail(ContractError::UnsupportedVersion,
                   "playback revision " + quoted(out.revision.c_str()) + " is not ether-playback-v3");
        }
        out.state = needString(r, doc, "state");
        out.allowed = needBool(r, doc, "allowed");
        out.installationId = needString(r, doc, "installation_id");
        const json* protocols = member(r, doc, "protocol_versions");
        if (protocols != nullptr) {
            if (!protocols->is_array()) {
                r.fail(ContractError::WrongType, "\"protocol_versions\" is not an array");
            } else {
                bool supports = false;
                for (const json& entry : *protocols) {
                    if (!entry.is_number_integer()) {
                        r.fail(ContractError::WrongType, "\"protocol_versions\" holds a non-integer");
                        break;
                    }
                    out.protocolVersions.push_back(entry.get<int>());
                    supports = supports || entry.get<int>() == 3;
                }
                if (!r.failed() && !supports) {
                    r.fail(ContractError::UnsupportedVersion, "server does not offer playback protocol 3");
                }
            }
        }
        out.features = needStringArray(r, doc, "features");
        out.deliveries = needStringArray(r, doc, "deliveries");
        // Additive optional direct_play_grants: {revision: <int>}. Wrong JSON
        // types are refused like every other field; an unknown revision is
        // kept for supportsDirectPlayGrants() to reject as unsupported.
        if (const json* grants = optionalMember(doc, "direct_play_grants"); grants != nullptr) {
            if (!grants->is_object()) {
                r.fail(ContractError::WrongType, "\"direct_play_grants\" is not an object");
            } else {
                const auto revision = grants->find("revision");
                if (revision == grants->end()) {
                    r.fail(ContractError::MissingField, "missing \"direct_play_grants.revision\"");
                } else if (!revision->is_number_integer() || revision->is_number_float()) {
                    r.fail(ContractError::WrongType,
                           "\"direct_play_grants.revision\" is not an integer");
                } else if (revision->is_number_unsigned()) {
                    const uint64_t value = revision->get<uint64_t>();
                    if (value > static_cast<uint64_t>(INT64_MAX)) {
                        r.fail(ContractError::UnsupportedVersion,
                               "\"direct_play_grants.revision\" is out of range");
                    } else {
                        out.directPlayGrantsRevision = static_cast<int64_t>(value);
                    }
                } else {
                    out.directPlayGrantsRevision = revision->get<int64_t>();
                }
            }
        }
        if (!r.failed() &&
            std::find(out.deliveries.begin(), out.deliveries.end(), "original_http") == out.deliveries.end()) {
            r.fail(ContractError::NotOriginalQuality,
                   "deliveries [" + joinStrings(out.deliveries) + "] do not include original_http");
        }
    }
    return finish(r, std::move(out));
}

namespace {

void parseRatingsFields(Reader& r, const json& obj, std::vector<RatingBadge>& ratingsOut,
                        double& ratingImdb, double& ratingTmdb, int& ratingRtCritic,
                        int& ratingRtAudience, double& ratingMal, int& ratingAnilist) {
    ratingTmdb = optDouble(r, obj, "rating_tmdb");
    ratingImdb = optDouble(r, obj, "rating_imdb");
    ratingRtCritic = optInt(r, obj, "rating_rt_critic");
    ratingRtAudience = optInt(r, obj, "rating_rt_audience");
    ratingMal = optDouble(r, obj, "rating_mal");
    ratingAnilist = optInt(r, obj, "rating_anilist");
    if (const json* arr = optionalMember(obj, "ratings"); arr != nullptr && arr->is_array()) {
        for (const json& entry : *arr) {
            if (!entry.is_object()) continue;
            RatingBadge b;
            b.source = optString(r, entry, "source");
            b.name = optString(r, entry, "name");
            b.display = optString(r, entry, "display");
            b.score = optDouble(r, entry, "score");
            if (r.failed()) break;
            if (!b.source.empty() && !b.display.empty()) {
                ratingsOut.push_back(std::move(b));
            }
        }
    }
}

void parseTitleCardObject(Reader& r, const json& card, TitleCard& item) {
    item.contentId = needString(r, card, "content_id");
    item.title = needString(r, card, "title", false);
    item.type = needString(r, card, "type");
    item.overview = optString(r, card, "overview");
    item.year = optInt(r, card, "year");
    item.runtimeMinutes = optInt(r, card, "runtime");
    item.genres = optStringArray(r, card, "genres");
    parseRatingsFields(r, card, item.ratings, item.ratingImdb, item.ratingTmdb, item.ratingRtCritic,
                       item.ratingRtAudience, item.ratingMal, item.ratingAnilist);
    item.contentRating = optString(r, card, "content_rating");
    item.playContentId = optString(r, card, "play_content_id");
    item.posterUrl = optString(r, card, "poster_url");
    item.backdropUrl = optString(r, card, "backdrop_url");
    item.logoUrl = optString(r, card, "logo_url");
    item.stillUrl = optString(r, card, "still_url");
    item.seriesId = optString(r, card, "series_id");
    item.seriesTitle = optString(r, card, "series_title");
    item.seasonNumber = optInt(r, card, "season_number");
    item.episodeNumber = optInt(r, card, "episode_number");
    item.itemSource = optString(r, card, "item_source");
    item.inProgress = item.itemSource == "in_progress";
    item.overlaySummary = optStringListOrObject(r, card, "overlay_summary");
    item.progressUpdatedAt = optString(r, card, "progress_updated_at");
    if (const json* state = optObject(r, card, "user_state")) {
        item.played = optBool(r, *state, "played");
    }
    item.positionSeconds = optDouble(r, card, "position_seconds");
    item.durationSeconds = optDouble(r, card, "duration_seconds");
}

void parseHomeSectionObject(Reader& r, const json& entry, HomeSection& section) {
    section.id = needString(r, entry, "id");
    section.title = needString(r, entry, "title", false);
    section.sectionType = needString(r, entry, "section_type");
    section.featured = optBool(r, entry, "featured");
    section.itemLimit = optInt(r, entry, "item_limit");
    section.totalCount = optInt(r, entry, "total_count");
    section.hasMore = optBool(r, entry, "has_more");
    const json* items = member(r, entry, "items");
    if (items != nullptr) {
        if (!items->is_array()) {
            r.fail(ContractError::WrongType, "\"items\" is not an array");
        } else {
            for (const json& card : *items) {
                if (r.failed()) break;
                if (!card.is_object()) {
                    r.fail(ContractError::WrongType, "a card entry is not an object");
                    break;
                }
                TitleCard item;
                parseTitleCardObject(r, card, item);
                if (r.failed()) break;
                section.items.push_back(std::move(item));
            }
        }
    }
}

} // namespace

Parsed<TitleCard> parseTitleCard(const std::string& body) {
    Reader r;
    json doc;
    TitleCard out;
    if (decode(r, body, doc)) {
        parseTitleCardObject(r, doc, out);
    }
    return finish(r, std::move(out));
}

Parsed<HomeSection> parseHomeSection(const std::string& body) {
    Reader r;
    json doc;
    HomeSection out;
    if (decode(r, body, doc)) {
        parseHomeSectionObject(r, doc, out);
    }
    return finish(r, std::move(out));
}

Parsed<HomePage> parseHomePage(const std::string& body) {
    Reader r;
    json doc;
    HomePage out;
    if (decode(r, body, doc)) {
        const json* sections = member(r, doc, "sections");
        if (sections != nullptr) {
            if (!sections->is_array()) {
                r.fail(ContractError::WrongType, "\"sections\" is not an array");
            } else {
                for (const json& entry : *sections) {
                    if (r.failed()) break;
                    if (!entry.is_object()) {
                        r.fail(ContractError::WrongType, "a section entry is not an object");
                        break;
                    }
                    HomeSection section;
                    parseHomeSectionObject(r, entry, section);
                    if (r.failed()) break;
                    out.sections.push_back(std::move(section));
                }
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<std::vector<UserLibrary>> parseUserLibraries(const std::string& body) {
    Reader r;
    json doc;
    std::vector<UserLibrary> out;
    if (decode(r, body, doc)) {
        const json* arr = optionalMember(doc, "items");
        if (arr == nullptr) arr = optionalMember(doc, "libraries");
        if (arr != nullptr && arr->is_array()) {
            for (const json& entry : *arr) {
                if (!entry.is_object()) continue;
                UserLibrary lib;
                lib.id = optString(r, entry, "id");
                lib.name = optString(r, entry, "name");
                lib.type = optString(r, entry, "type");
                lib.sortOrder = optInt(r, entry, "sort_order");
                if (r.failed()) break;
                if (!lib.id.empty()) out.push_back(std::move(lib));
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<std::vector<CollectionSummary>> parseServerCollections(const std::string& body) {
    Reader r;
    json doc;
    std::vector<CollectionSummary> out;
    if (decode(r, body, doc)) {
        const json* libs = optionalMember(doc, "libraries");
        if (libs != nullptr && libs->is_array()) {
            for (const json& lib : *libs) {
                if (!lib.is_object()) continue;
                const std::string libId = optString(r, lib, "library_id");
                const std::string libName = optString(r, lib, "library_name");
                const json* cols = optionalMember(lib, "collections");
                if (cols == nullptr || !cols->is_array()) continue;
                for (const json& c : *cols) {
                    if (!c.is_object()) continue;
                    CollectionSummary col;
                    col.id = optString(r, c, "id");
                    col.title = optString(r, c, "title");
                    if (col.title.empty()) col.title = optString(r, c, "name");
                    col.overview = optString(r, c, "description");
                    col.posterUrl = optString(r, c, "poster_url");
                    col.backdropUrl = optString(r, c, "backdrop_url");
                    col.itemCount = optInt(r, c, "item_count");
                    col.libraryId = libId;
                    col.libraryName = libName;
                    col.personal = false;
                    if (r.failed()) break;
                    if (!col.id.empty()) out.push_back(std::move(col));
                }
                if (r.failed()) break;
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<std::vector<CollectionSummary>> parsePersonalCollections(const std::string& body) {
    Reader r;
    json doc;
    std::vector<CollectionSummary> out;
    if (decode(r, body, doc)) {
        const json* items = optionalMember(doc, "items");
        if (items != nullptr && items->is_array()) {
            for (const json& c : *items) {
                if (!c.is_object()) continue;
                CollectionSummary col;
                col.id = optString(r, c, "id");
                col.title = optString(r, c, "name");
                if (col.title.empty()) col.title = optString(r, c, "title");
                col.overview = optString(r, c, "description");
                col.posterUrl = optString(r, c, "poster_url");
                col.backdropUrl = optString(r, c, "backdrop_url");
                col.itemCount = optInt(r, c, "item_count");
                col.libraryName = "My Collections";
                col.personal = true;
                if (r.failed()) break;
                if (!col.id.empty()) out.push_back(std::move(col));
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<std::vector<TitleCard>> parseCollectionItems(const std::string& body) {
    Reader r;
    json doc;
    std::vector<TitleCard> out;
    if (decode(r, body, doc)) {
        const json* items = optionalMember(doc, "items");
        if (items != nullptr && items->is_array()) {
            for (const json& card : *items) {
                if (!card.is_object()) continue;
                TitleCard item;
                item.contentId = optString(r, card, "content_id");
                if (item.contentId.empty()) item.contentId = optString(r, card, "id");
                if (item.contentId.empty()) item.contentId = optString(r, card, "media_item_id");
                item.title = optString(r, card, "title");
                item.type = optString(r, card, "type");
                if (item.type.empty()) item.type = "movie";
                item.overview = optString(r, card, "overview");
                item.year = optInt(r, card, "year");
                item.runtimeMinutes = optInt(r, card, "runtime");
                item.playContentId = optString(r, card, "play_content_id");
                item.posterUrl = optString(r, card, "poster_url");
                item.backdropUrl = optString(r, card, "backdrop_url");
                item.logoUrl = optString(r, card, "logo_url");
                item.stillUrl = optString(r, card, "still_url");
                item.seriesId = optString(r, card, "series_id");
                item.seriesTitle = optString(r, card, "series_title");
                item.seasonNumber = optInt(r, card, "season_number");
                item.episodeNumber = optInt(r, card, "episode_number");
                if (const json* state = optObject(r, card, "user_state")) {
                    item.played = optBool(r, *state, "played");
                }
                item.positionSeconds = optDouble(r, card, "position_seconds");
                item.durationSeconds = optDouble(r, card, "duration_seconds");
                if (r.failed()) break;
                if (!item.contentId.empty()) out.push_back(std::move(item));
            }
        }
    }
    return finish(r, std::move(out));
}

namespace {
std::vector<MediaVersion> parseVersionArray(Reader& r, const json& arr) {
    std::vector<MediaVersion> out;
    if (!arr.is_array()) {
        r.fail(ContractError::WrongType, "versions list is not an array");
        return out;
    }
    for (const json& entry : arr) {
        if (r.failed()) break;
        if (!entry.is_object()) {
            r.fail(ContractError::WrongType, "a version entry is not an object");
            break;
        }
        MediaVersion version;
        version.fileId = needString(r, entry, "file_id");
        version.resolution = optString(r, entry, "resolution");
        version.videoCodec = optString(r, entry, "codec_video");
        version.audioCodec = optString(r, entry, "codec_audio");
        version.container = optString(r, entry, "container");
        version.fileName = optString(r, entry, "file_name");
        version.hdr = optBool(r, entry, "hdr");
        version.durationSeconds = static_cast<int64_t>(optDouble(r, entry, "duration"));
        version.fileSize = static_cast<int64_t>(optDouble(r, entry, "file_size"));
        version.bitrateKbps = static_cast<int>(optDouble(r, entry, "bitrate"));
        version.placeholder = optBool(r, entry, "placeholder");
        version.autoSlot = optBool(r, entry, "auto_slot");
        version.isPack = optBool(r, entry, "is_pack");
        version.packLabel = optString(r, entry, "pack_label");
        version.packSizeBytes = static_cast<int64_t>(optDouble(r, entry, "pack_size_bytes"));
        version.qualityLabel = optString(r, entry, "quality_label");
        version.releaseName = optString(r, entry, "release_name");
        version.dynamicRange = optString(r, entry, "dynamic_range");
        if (r.failed()) break;
        out.push_back(std::move(version));
    }
    return out;
}
} // namespace

Parsed<ItemDetail> parseItemDetail(const std::string& body) {
    Reader r;
    json doc;
    ItemDetail out;
    if (decode(r, body, doc)) {
        out.contentId = needString(r, doc, "content_id");
        out.title = needString(r, doc, "title", false);
        out.type = needString(r, doc, "type");
        out.overview = optString(r, doc, "overview");
        out.backdropUrl = optString(r, doc, "backdrop_url");
        out.logoUrl = optString(r, doc, "logo_url");
        out.seriesId = optString(r, doc, "series_id");
        out.seriesTitle = optString(r, doc, "series_title");
        out.seasonNumber = optInt(r, doc, "season_number");
        out.episodeNumber = optInt(r, doc, "episode_number");
        out.year = optInt(r, doc, "year");
        out.runtimeMinutes = optInt(r, doc, "runtime");
        out.genres = optStringArray(r, doc, "genres");
        out.contentRating = optString(r, doc, "content_rating");
        out.releaseDate = optString(r, doc, "release_date");
        parseRatingsFields(r, doc, out.ratings, out.ratingImdb, out.ratingTmdb, out.ratingRtCritic,
                           out.ratingRtAudience, out.ratingMal, out.ratingAnilist);
        if (const json* segs = optionalMember(doc, "marker_segments"); segs && segs->is_array()) {
            for (const json& seg : *segs) {
                if (!seg.is_object()) continue;
                SkipMarker m;
                m.kind = optString(r, seg, "kind");
                m.startSeconds = optDouble(r, seg, "start_seconds");
                m.endSeconds = optDouble(r, seg, "end_seconds");
                if (r.failed()) break;
                if ((m.kind == "intro" || m.kind == "recap" || m.kind == "credits" ||
                     m.kind == "preview") &&
                    m.startSeconds >= 0.0 && m.endSeconds > m.startSeconds) {
                    out.markers.push_back(std::move(m));
                }
            }
        }
        if (const json* data = optObject(r, doc, "user_data")) {
            out.played = optBool(r, *data, "played");
            out.inProgress = optBool(r, *data, "is_in_progress");
            out.positionSeconds = optDouble(r, *data, "position_seconds");
            out.lastFileId = optString(r, *data, "last_file_id");
        }
        const json* versions = member(r, doc, "versions");
        if (versions != nullptr) {
            out.versions = parseVersionArray(r, *versions);
        }
    }
    return finish(r, std::move(out));
}

Parsed<std::vector<MediaVersion>> parseItemVersions(const std::string& body) {
    Reader r;
    json doc;
    std::vector<MediaVersion> out;
    if (decode(r, body, doc)) {
        const json* items = member(r, doc, "items");
        if (items == nullptr) {
            r.fail(ContractError::MissingField, "\"items\" is missing");
        } else {
            out = parseVersionArray(r, *items);
        }
    }
    return finish(r, std::move(out));
}

Parsed<std::vector<SeriesChild>> parseSeriesChildren(const std::string& body) {
    Reader r;
    json doc;
    std::vector<SeriesChild> out;
    if (decode(r, body, doc)) {
        const json* items = member(r, doc, "items");
        if (items == nullptr || !items->is_array()) {
            r.fail(ContractError::WrongType, "\"items\" is missing or not an array");
        } else {
            out.reserve(items->size());
            for (const json& entry : *items) {
                if (r.failed()) break;
                if (!entry.is_object()) {
                    r.fail(ContractError::WrongType, "a series child entry is not an object");
                    break;
                }
                SeriesChild child;
                child.contentId = optString(r, entry, "content_id");
                child.playContentId = optString(r, entry, "play_content_id");
                child.title = optString(r, entry, "title");
                child.type = optString(r, entry, "type");
                child.overview = optString(r, entry, "overview");
                child.year = optInt(r, entry, "year");
                child.seasonNumber = optInt(r, entry, "season_number");
                child.episodeNumber = optInt(r, entry, "episode_number");
                child.episodeCount = optInt(r, entry, "episode_count");
                child.runtimeMinutes = optInt(r, entry, "runtime");
                child.isSpecials = optBool(r, entry, "is_specials");
                child.posterUrl = optString(r, entry, "poster_url");
                child.backdropUrl = optString(r, entry, "backdrop_url");
                child.stillUrl = optString(r, entry, "still_url");
                if (const json* data = optObject(r, entry, "user_data")) {
                    child.played = optBool(r, *data, "played");
                    child.inProgress = optBool(r, *data, "is_in_progress");
                    child.positionSeconds = optDouble(r, *data, "position_seconds");
                    child.durationSeconds = optDouble(r, *data, "duration_seconds");
                }
                if (r.failed()) break;
                out.push_back(std::move(child));
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<PlaybackPlan> parseOriginalPlaybackPlan(const std::string& body) {
    Reader r;
    json doc;
    PlaybackPlan out;
    if (!decode(r, body, doc)) {
        return finish(r, std::move(out));
    }
    out.outcome = needString(r, doc, "outcome");
    out.protocolVersion = needInt(r, doc, "protocol_version");
    if (!r.failed() && out.protocolVersion != 3) {
        r.fail(ContractError::UnsupportedVersion,
               "playback protocol " + std::to_string(out.protocolVersion) + " is not 3");
    }
    out.sessionId = needString(r, doc, "session_id");
    if (!r.failed() && out.outcome != "playable") {
        // "adaptation_unavailable" and any other outcome carry no original
        // stream: there is nothing the client may play.
        r.fail(ContractError::NotOriginalQuality, "outcome " + quoted(out.outcome.c_str()) + " is not playable");
    }
    const json& plan = needObject(r, doc, "playback_plan");
    if (!r.failed()) {
        out.planId = needString(r, plan, "plan_id");
        // §6.1/§6.3: both the document and the nested plan state protocol 3. A
        // plan in another revision is not a document this client understands.
        const int nestedVersion = needInt(r, plan, "protocol_version");
        if (!r.failed() && nestedVersion != 3) {
            r.fail(ContractError::UnsupportedVersion,
                   "\"playback_plan.protocol_version\" is " + std::to_string(nestedVersion) + ", not 3");
        }
        const json* planSession = member(r, plan, "session_id");
        if (planSession != nullptr && (!planSession->is_string() ||
                                       planSession->get<std::string>() != out.sessionId)) {
            r.fail(ContractError::WrongType, "\"playback_plan.session_id\" does not match \"session_id\"");
        }
        // Only the original file plays: a remux or transcode answer is a
        // different, lossy route and must never be accepted as direct play.
        out.delivery = needString(r, plan, "delivery");
        if (!r.failed() && out.delivery != "original_http") {
            r.fail(ContractError::NotOriginalQuality,
                   "delivery " + quoted(out.delivery.c_str()) + " is not original playback");
        }
        out.decisionReason = needString(r, plan, "decision_reason", false);
        const json& stream = needObject(r, plan, "stream");
        if (!r.failed()) {
            out.stream.url = needString(r, stream, "url");
            out.stream.protocol = needString(r, stream, "protocol");
            out.stream.container = needString(r, stream, "container", false);
            out.stream.mimeType = needString(r, stream, "mime_type");
            if (!r.failed() && out.stream.protocol != "http_progressive") {
                r.fail(ContractError::NotOriginalQuality,
                       "stream protocol " + quoted(out.stream.protocol.c_str()) +
                           " is not the original file over http_progressive");
            }
            if (!r.failed() && out.stream.url.rfind("/api/v2/stream/", 0) != 0) {
                // The URL is not quoted: a signed query value must never reach a
                // diagnostic (Astra 2026-12-13 P0.5).
                r.fail(ContractError::NotOriginalQuality,
                       "stream url is not the session's /api/v2/stream/{session} original file");
            }
            if (const json* headers = optionalMember(stream, "headers"); headers != nullptr) {
                if (!headers->is_object()) {
                    r.fail(ContractError::WrongType, "\"stream.headers\" is not an object");
                } else {
                    for (const auto& [name, value] : headers->items()) {
                        if (!value.is_string()) {
                            r.fail(ContractError::WrongType, "\"stream.headers\" holds a non-string value");
                            break;
                        }
                        out.stream.headers[name] = value.get<std::string>();
                    }
                }
            }
        }
        const json* transformations = member(r, plan, "transformations");
        if (transformations != nullptr) {
            if (!transformations->is_array()) {
                r.fail(ContractError::WrongType, "\"transformations\" is not an array");
            } else if (!transformations->empty()) {
                // A direct copy reports none; anything listed means the bytes
                // were re-encoded, burned in or re-muxed.
                r.fail(ContractError::NotOriginalQuality,
                       "plan reports " + std::to_string(transformations->size()) +
                           " transformation(s) over the original file");
            }
        }
        const json& timeline = needObject(r, plan, "timeline");
        if (!r.failed()) {
            out.timeline.sourceStartSeconds = needDouble(r, timeline, "source_start_seconds");
            out.timeline.streamOriginSeconds = needDouble(r, timeline, "stream_origin_seconds");
            out.timeline.playerStartSeconds = needDouble(r, timeline, "player_start_seconds");
            out.timeline.timelineOffsetSeconds = needDouble(r, timeline, "timeline_offset_seconds");
            out.timeline.canSeekAnywhere = needBool(r, timeline, "can_seek_anywhere");
            out.timeline.seekRestoration = needString(r, timeline, "seek_restoration");
            if (!r.failed() &&
                (!std::isfinite(out.timeline.playerStartSeconds) || out.timeline.playerStartSeconds < 0)) {
                r.fail(ContractError::WrongType,
                       "\"timeline.player_start_seconds\" is not a finite player position >= 0");
            }
        }
        // §6.3: the plan names the attempt it belongs to and the file its source
        // carries. A plan cannot be matched to this client's attempt without them.
        if (!r.failed()) {
            out.planAttemptKey = needString(r, plan, "plan_attempt_key");
            if (!r.failed() && out.planAttemptKey != out.planId) {
                r.fail(ContractError::Malformed,
                       "\"playback_plan.plan_attempt_key\" is not the plan's own \"plan_id\"");
            }
        }
        const json& source = needObject(r, plan, "source");
        if (!r.failed()) {
            out.requestedMediaFileId = needId(r, plan, "requested_media_file_id");
            out.effectiveMediaFileId = needId(r, plan, "effective_media_file_id");
            out.sourceMediaFileId = needId(r, source, "media_file_id");
        }
        if (auto recipe = optionalMember(plan, "effective_recipe"); recipe && recipe->is_object()) {
            for (const char* axis : {"width", "height", "frame_rate", "fps"}) {
                if (!source.contains(axis) || !recipe->contains(axis)) continue;
                const json& s = source.at(axis);
                const json& e = recipe->at(axis);
                const bool same =
                    (s.is_number() && e.is_number())
                        ? std::fabs(s.get<double>() - e.get<double>()) <= 0.05
                        : (s == e);
                if (!same) {
                    r.fail(ContractError::NotOriginalQuality,
                           std::string("delivery ") + axis + " differs from the original");
                    break;
                }
            }
        }
        const json& selected = needObject(r, plan, "selected_tracks");
        if (!r.failed()) {
            const json& audio = needObject(r, selected, "audio");
            if (!r.failed()) {
                out.audioTrackId = needString(r, audio, "id");
                out.audioTrackIndex = needInt(r, audio, "index");
                if (!r.failed() && out.audioTrackIndex < 0) {
                    r.fail(ContractError::WrongType, "\"selected_tracks.audio.index\" is negative");
                }
            }
        }
        if (const json* subtitle = optionalMember(plan, "subtitle"); subtitle != nullptr) {
            if (!subtitle->is_object()) {
                r.fail(ContractError::WrongType, "\"subtitle\" is not an object");
            } else {
                out.subtitleMode = optionalString(*subtitle, "mode");
                out.subtitleTrackId = optionalString(*subtitle, "track_id");
                if (out.subtitleMode == "render") {
                    const json* embedded = optionalMember(*subtitle, "embedded");
                    const json* streamIndex = embedded != nullptr ? optionalMember(*embedded, "stream_index") : nullptr;
                    if (streamIndex == nullptr || !streamIndex->is_number_integer()) {
                        r.fail(ContractError::MissingField,
                               "a rendered subtitle needs \"embedded.stream_index\"");
                    }
                }
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<ProgressAck> parseProgressAck(const std::string& body) {
    Reader r;
    json doc;
    ProgressAck out;
    if (decode(r, body, doc)) {
        out.outcome = needString(r, doc, "outcome");
        const bool carriesSample = !r.failed() && (out.outcome == "applied" || out.outcome == "replayed");
        if (carriesSample || (out.outcome == "stopped" && doc.contains("accepted") && !doc.at("accepted").is_null())) {
            const json& accepted = needObject(r, doc, "accepted");
            if (!r.failed()) {
                out.positionSeconds = needDouble(r, accepted, "position");
                out.sequence = static_cast<uint64_t>(needDouble(r, accepted, "sequence"));
                out.isPaused = needBool(r, accepted, "is_paused");
            }
        }
        out.stopId = optionalString(doc, "stop_id");
    }
    return finish(r, std::move(out));
}

Parsed<ApiProblem> parseApiProblem(const std::string& body) {
    Reader r;
    json doc;
    ApiProblem out;
    if (decode(r, body, doc)) {
        out.type = needString(r, doc, "type");
        out.title = needString(r, doc, "title", false);
        out.status = needInt(r, doc, "status");
        out.detail = optionalString(doc, "detail");
        out.instance = optionalString(doc, "instance");
    }
    return finish(r, std::move(out));
}

} // namespace ether
