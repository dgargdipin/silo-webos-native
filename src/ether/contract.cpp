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
                    HomeSection section;
                    section.id = needString(r, entry, "id");
                    section.title = needString(r, entry, "title", false);
                    section.sectionType = needString(r, entry, "section_type");
                    section.featured = optionalBool(entry, "featured");
                    const json* limit = optionalMember(entry, "item_limit");
                    section.itemLimit = limit != nullptr && limit->is_number_integer() ? limit->get<int>() : 0;
                    const json* items = member(r, entry, "items");
                    if (items != nullptr) {
                        if (!items->is_array()) {
                            r.fail(ContractError::WrongType, "\"items\" is not an array");
                        } else {
                            for (const json& card : *items) {
                                TitleCard item;
                                item.contentId = needString(r, card, "content_id");
                                item.title = needString(r, card, "title", false);
                                item.type = needString(r, card, "type");
                                item.overview = optionalString(card, "overview");
                                item.playContentId = optionalString(card, "play_content_id");
                                item.posterUrl = optionalString(card, "poster_url");
                                item.backdropUrl = optionalString(card, "backdrop_url");
                                item.logoUrl = optionalString(card, "logo_url");
                                item.stillUrl = optionalString(card, "still_url");
                                if (const json* state = optionalMember(card, "user_state"); state != nullptr) {
                                    item.played = optionalBool(*state, "played");
                                }
                                const json* source = optionalMember(card, "item_source");
                                item.inProgress = source != nullptr && source->is_string() &&
                                                 source->get<std::string>() == "in_progress";
                                item.positionSeconds = optionalDouble(card, "position_seconds");
                                item.durationSeconds = optionalDouble(card, "duration_seconds");
                                section.items.push_back(std::move(item));
                            }
                        }
                    }
                    if (r.failed()) {
                        break;
                    }
                    out.sections.push_back(std::move(section));
                }
            }
        }
    }
    return finish(r, std::move(out));
}

Parsed<ItemDetail> parseItemDetail(const std::string& body) {
    Reader r;
    json doc;
    ItemDetail out;
    if (decode(r, body, doc)) {
        out.contentId = needString(r, doc, "content_id");
        out.title = needString(r, doc, "title", false);
        out.type = needString(r, doc, "type");
        out.overview = optionalString(doc, "overview");
        const json* year = optionalMember(doc, "year");
        out.year = year != nullptr && year->is_number_integer() ? year->get<int>() : 0;
        if (const json* data = optionalMember(doc, "user_data"); data != nullptr) {
            out.played = optionalBool(*data, "played");
            out.inProgress = optionalBool(*data, "is_in_progress");
            out.positionSeconds = optionalDouble(*data, "position_seconds");
        }
        const json* versions = member(r, doc, "versions");
        if (versions != nullptr) {
            if (!versions->is_array()) {
                r.fail(ContractError::WrongType, "\"versions\" is not an array");
            } else {
                for (const json& entry : *versions) {
                    MediaVersion version;
                    version.fileId = needString(r, entry, "file_id");
                    version.resolution = optionalString(entry, "resolution");
                    version.videoCodec = optionalString(entry, "codec_video");
                    version.audioCodec = optionalString(entry, "codec_audio");
                    version.container = optionalString(entry, "container");
                    version.fileName = optionalString(entry, "file_name");
                    version.hdr = optionalBool(entry, "hdr");
                    version.durationSeconds = static_cast<int64_t>(optionalDouble(entry, "duration"));
                    version.fileSize = static_cast<int64_t>(optionalDouble(entry, "file_size"));
                    version.bitrateKbps = static_cast<int>(optionalDouble(entry, "bitrate"));
                    if (r.failed()) {
                        break;
                    }
                    out.versions.push_back(std::move(version));
                }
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
        if (carriesSample) {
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
