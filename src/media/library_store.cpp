#include "media/library_store.hpp"

#include <algorithm>
#include <climits>
#include <filesystem>
#include <sys/stat.h>

#include <nlohmann/json.hpp>

namespace media {

const char* trackKindName(TrackKind kind) {
    switch (kind) {
        case TrackKind::Audio: return "audio";
        case TrackKind::Subtitle: return "subtitle";
    }
    return "audio";
}

std::optional<TrackKind> parseTrackKind(std::string_view name) {
    if (name == "audio") return TrackKind::Audio;
    if (name == "subtitle") return TrackKind::Subtitle;
    return std::nullopt;
}

namespace {

constexpr int64_t kSchemaVersion = 1;

LibraryEntry* findEntry(std::vector<LibraryEntry>& entries, const std::string& id) {
    for (LibraryEntry& e : entries)
        if (e.id == id) return &e;
    return nullptr;
}

bool readString(const nlohmann::json& j, const char* key, bool required, std::string& out,
                std::string& why) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        if (!required) return true;
        why = std::string("missing \"") + key + "\"";
        return false;
    }
    if (!it->is_string()) {
        why = std::string("\"") + key + "\" is not a string";
        return false;
    }
    out = it->get<std::string>();
    if (required && out.empty()) {
        why = std::string("empty \"") + key + "\"";
        return false;
    }
    return true;
}

bool readInt(const nlohmann::json& j, const char* key, int64_t& out, std::string& why) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return true;
    if (!it->is_number_integer()) {
        why = std::string("\"") + key + "\" is not an integer";
        return false;
    }
    out = it->get<int64_t>();
    if (out < 0) {
        why = std::string("\"") + key + "\" is negative";
        return false;
    }
    return true;
}

bool preferenceKeyValid(const TrackPreference& preference, std::string& why) {
    if (preference.profileScope.empty()) {
        why = "empty \"profileScope\"";
        return false;
    }
    if (preference.mediaId.empty()) {
        why = "empty \"mediaId\"";
        return false;
    }
    if (preference.sourceId.empty()) {
        why = "empty \"sourceId\"";
        return false;
    }
    if (preference.identityStrength == IdentityStrength::Unknown) {
        why = "\"identityStrength\" is unknown";
        return false;
    }
    if (preference.explicitOff && preference.kind != TrackKind::Subtitle) {
        why = "\"explicitOff\" is only valid for subtitles";
        return false;
    }
    if (!preference.explicitOff && preference.stableTrackId.empty() &&
        preference.language.empty() && preference.codec.empty()) {
        why = "preference names no track identity or fingerprint";
        return false;
    }
    if (preference.subtitleDelayMs < -10000 || preference.subtitleDelayMs > 10000) {
        why = "\"subtitleDelayMs\" is out of range";
        return false;
    }
    if (preference.subtitleSizeIndex < 0 || preference.subtitleSizeIndex > 4) {
        why = "\"subtitleSizeIndex\" is out of range";
        return false;
    }
    if (preference.subtitleOffset < 0 || preference.subtitleOffset > 2) {
        why = "\"subtitleOffset\" is out of range";
        return false;
    }
    if (preference.subtitleBackground < 0 || preference.subtitleBackground > 2) {
        why = "\"subtitleBackground\" is out of range";
        return false;
    }
    return true;
}

bool readSignedInt(const nlohmann::json& j, const char* key, int64_t& out, std::string& why) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return true;
    if (!it->is_number_integer()) {
        why = std::string("\"") + key + "\" is not an integer";
        return false;
    }
    out = it->get<int64_t>();
    return true;
}

bool readPreference(const nlohmann::json& j, TrackPreference& out, std::string& why) {
    if (!j.is_object()) {
        why = "preference is not an object";
        return false;
    }
    if (!readString(j, "profileScope", false, out.profileScope, why)) return false;
    if (!readString(j, "mediaId", true, out.mediaId, why)) return false;
    if (!readString(j, "sourceId", true, out.sourceId, why)) return false;
    std::string strength;
    if (!readString(j, "identityStrength", true, strength, why)) return false;
    const std::optional<IdentityStrength> parsed = parseIdentityStrength(strength);
    if (!parsed || *parsed == IdentityStrength::Unknown) {
        why = "\"identityStrength\" is not a known strength";
        return false;
    }
    out.identityStrength = *parsed;
    std::string kind;
    if (!readString(j, "kind", true, kind, why)) return false;
    const std::optional<TrackKind> parsedKind = parseTrackKind(kind);
    if (!parsedKind) {
        why = "\"kind\" is not audio or subtitle";
        return false;
    }
    out.kind = *parsedKind;
    if (!readString(j, "stableTrackId", false, out.stableTrackId, why)) return false;
    if (!readString(j, "language", false, out.language, why)) return false;
    if (!readString(j, "codec", false, out.codec, why)) return false;
    if (!readString(j, "channelLayout", false, out.channelLayout, why)) return false;
    if (!readString(j, "titleHint", false, out.titleHint, why)) return false;
    const auto explicitOff = j.find("explicitOff");
    if (explicitOff != j.end() && !explicitOff->is_null()) {
        if (!explicitOff->is_boolean()) {
            why = "\"explicitOff\" is not a boolean";
            return false;
        }
        out.explicitOff = explicitOff->get<bool>();
    }
    int64_t revision = 0;
    if (!readInt(j, "selectionRevision", revision, why)) return false;
    out.selectionRevision = static_cast<uint64_t>(revision);
    int64_t delayMs = 0, sizeIndex = 1, offset = 0, background = 1;
    if (!readSignedInt(j, "subtitleDelayMs", delayMs, why)) return false;
    if (!readSignedInt(j, "subtitleSizeIndex", sizeIndex, why)) return false;
    if (!readSignedInt(j, "subtitleOffset", offset, why)) return false;
    if (!readSignedInt(j, "subtitleBackground", background, why)) return false;
    if (delayMs < -10000 || delayMs > 10000) {
        why = "\"subtitleDelayMs\" is out of range";
        return false;
    }
    if (sizeIndex < 0 || sizeIndex > 4) {
        why = "\"subtitleSizeIndex\" is out of range";
        return false;
    }
    if (offset < 0 || offset > 2) {
        why = "\"subtitleOffset\" is out of range";
        return false;
    }
    if (background < 0 || background > 2) {
        why = "\"subtitleBackground\" is out of range";
        return false;
    }
    out.subtitleDelayMs = static_cast<int>(delayMs);
    out.subtitleSizeIndex = static_cast<int>(sizeIndex);
    out.subtitleOffset = static_cast<int>(offset);
    out.subtitleBackground = static_cast<int>(background);
    return preferenceKeyValid(out, why);
}

bool readEntry(const nlohmann::json& j, LibraryEntry& out, std::string& why) {
    if (!j.is_object()) {
        why = "entry is not an object";
        return false;
    }
    if (!readString(j, "id", true, out.id, why)) return false;
    if (!readString(j, "title", false, out.title, why)) return false;
    if (!readString(j, "sourceUri", false, out.sourceUri, why)) return false;
    // The saved link's opaque id. Absent in a file written before ids existed;
    // such a record keeps an empty id and is never guessed onto a source.
    if (!readString(j, "sourceId", false, out.sourceId, why)) return false;
    // Every identity an earlier build could store was strong (a verified digest
    // or a local file's stat identity), so an absent word means verified.
    std::string strength;
    if (!readString(j, "identityStrength", false, strength, why)) return false;
    if (!strength.empty()) {
        const std::optional<IdentityStrength> parsed = parseIdentityStrength(strength);
        if (!parsed) {
            why = "\"identityStrength\" is not a known strength";
            return false;
        }
        out.identityStrength = *parsed;
    }
    if (!readInt(j, "positionNs", out.positionNs, why)) return false;
    if (!readInt(j, "durationNs", out.durationNs, why)) return false;
    if (!readInt(j, "updatedAtMs", out.updatedAtMs, why)) return false;
    const auto watched = j.find("watched");
    if (watched != j.end() && !watched->is_null()) {
        if (!watched->is_boolean()) {
            why = "\"watched\" is not a boolean";
            return false;
        }
        out.watched = watched->get<bool>();
    }
    // Tolerate one impossible entry instead of rejecting the document: an
    // earlier build could persist position > duration, and losing every title
    // to rescue one is the worse failure. The bound is dropped, the position
    // kept, and the caller reports that it repaired the record.
    if (out.durationNs > 0 && out.positionNs > out.durationNs) {
        out.durationNs = 0;
        out.repaired = true;
    }
    return true;
}

bool findPreferenceIn(const std::vector<TrackPreference>& preferences,
                      const std::string& profileScope, const std::string& mediaId,
                      const std::string& sourceId, TrackKind kind) {
    for (const TrackPreference& preference : preferences)
        if (preference.profileScope == profileScope && preference.mediaId == mediaId &&
            preference.sourceId == sourceId && preference.kind == kind)
            return true;
    return false;
}

nlohmann::json preferenceJson(const TrackPreference& p) {
    return {{"profileScope", p.profileScope},
            {"mediaId", p.mediaId},
            {"sourceId", p.sourceId},
            {"identityStrength", identityStrengthName(p.identityStrength)},
            {"kind", trackKindName(p.kind)},
            {"stableTrackId", p.stableTrackId},
            {"language", p.language},
            {"codec", p.codec},
            {"channelLayout", p.channelLayout},
            {"titleHint", p.titleHint},
            {"explicitOff", p.explicitOff},
            {"selectionRevision", p.selectionRevision},
            {"subtitleDelayMs", p.subtitleDelayMs},
            {"subtitleSizeIndex", p.subtitleSizeIndex},
            {"subtitleOffset", p.subtitleOffset},
            {"subtitleBackground", p.subtitleBackground}};
}

nlohmann::json preferencesArrayJson(const std::vector<TrackPreference>& preferences) {
    nlohmann::json out = nlohmann::json::array();
    for (const TrackPreference& p : preferences) out.push_back(preferenceJson(p));
    return out;
}

bool strongPinEtag(const std::string& etag) {
    if (etag.size() < 2 || etag.front() != '"' || etag.back() != '"') return false;
    for (std::size_t i = 1; i + 1 < etag.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(etag[i]);
        if (c != 0x21 && !(c >= 0x23 && c <= 0x7E) && c < 0x80) return false;
    }
    return true;
}

bool pinKeyValid(const DirectPlayPin& pin, std::string& why) {
    if (pin.scopeKey.empty() || pin.scopeKey == "local-only") {
        why = "invalid or empty \"scopeKey\"";
        return false;
    }
    if (pin.scopeKey.find("://") != std::string::npos) {
        why = "\"scopeKey\" must not be a URL";
        return false;
    }
    if (pin.itemId.empty()) {
        why = "empty \"itemId\"";
        return false;
    }
    if (pin.editionId.empty()) {
        why = "empty \"editionId\"";
        return false;
    }
    if (pin.representationId.empty()) {
        why = "empty \"representationId\"";
        return false;
    }
    if (pin.byteLength <= 0) {
        why = "\"byteLength\" is not positive";
        return false;
    }
    if (!strongPinEtag(pin.strongEtag)) {
        why = "\"strongEtag\" is not an exact quoted strong entity-tag";
        return false;
    }
    if (pin.contentEncoding != "identity") {
        why = "\"contentEncoding\" is not identity";
        return false;
    }
    if (!pin.selection.empty() && pin.selection != "auto" && pin.selection != "explicit") {
        why = "\"selection\" is not auto or explicit";
        return false;
    }
    if (pin.fileId.find("://") != std::string::npos) {
        why = "\"fileId\" must not be a URL";
        return false;
    }
    if (pin.updatedAtMs < 0) {
        why = "\"updatedAtMs\" is negative";
        return false;
    }
    return true;
}

const char* const kForbiddenPinFields[] = {
    "mediaUrl", "media_url", "renewalHandle", "renewal_handle", "grantId", "grant_id",
    "token", "bearerToken", "bearer_token", "url", "uri", "authorization",
};

bool pinJsonPrivate(const nlohmann::json& j, std::string& why) {
    if (!j.is_object()) {
        why = "pin is not an object";
        return false;
    }
    for (const char* key : kForbiddenPinFields) {
        if (j.contains(key)) {
            why = std::string("forbidden capability field \"") + key +
                  "\" may not be persisted in the selector sidecar";
            return false;
        }
    }
    return true;
}

nlohmann::json pinJson(const DirectPlayPin& p) {
    return {{"scopeKey", p.scopeKey},
            {"itemId", p.itemId},
            {"selection", p.selection},
            {"fileId", p.fileId},
            {"editionId", p.editionId},
            {"representationId", p.representationId},
            {"byteLength", p.byteLength},
            {"strongEtag", p.strongEtag},
            {"contentEncoding", p.contentEncoding},
            {"title", p.title},
            {"versionLabel", p.versionLabel},
            {"updatedAtMs", p.updatedAtMs}};
}

nlohmann::json pinsArrayJson(const std::vector<DirectPlayPin>& pins) {
    nlohmann::json out = nlohmann::json::array();
    for (const DirectPlayPin& p : pins) out.push_back(pinJson(p));
    return out;
}

const DirectPlayPin* findPinIn(const std::vector<DirectPlayPin>& pins, const std::string& scopeKey,
                               const std::string& itemId, const std::string& editionId,
                               const std::string& representationId) {
    for (const DirectPlayPin& p : pins) {
        if (p.scopeKey != scopeKey || p.itemId != itemId) continue;
        if (!editionId.empty() && p.editionId != editionId) continue;
        if (!representationId.empty() && p.representationId != representationId) continue;
        return &p;
    }
    return nullptr;
}

bool readPin(const nlohmann::json& j, DirectPlayPin& out, std::string& why) {
    if (!pinJsonPrivate(j, why)) return false;
    if (!readString(j, "scopeKey", true, out.scopeKey, why)) return false;
    if (!readString(j, "itemId", true, out.itemId, why)) return false;
    if (!readString(j, "selection", false, out.selection, why)) return false;
    if (!readString(j, "fileId", false, out.fileId, why)) return false;
    if (!readString(j, "editionId", true, out.editionId, why)) return false;
    if (!readString(j, "representationId", true, out.representationId, why)) return false;
    const auto length = j.find("byteLength");
    if (length == j.end() || !length->is_number_integer() || length->is_number_float()) {
        why = "\"byteLength\" is missing or not an integer";
        return false;
    }
    if (length->is_number_unsigned()) {
        const uint64_t value = length->get<uint64_t>();
        if (value == 0 || value > static_cast<uint64_t>(INT64_MAX)) {
            why = "\"byteLength\" is outside positive signed 64-bit range";
            return false;
        }
        out.byteLength = static_cast<int64_t>(value);
    } else {
        out.byteLength = length->get<int64_t>();
    }
    if (!readString(j, "strongEtag", true, out.strongEtag, why)) return false;
    if (!readString(j, "contentEncoding", true, out.contentEncoding, why)) return false;
    if (!readString(j, "title", false, out.title, why)) return false;
    if (!readString(j, "versionLabel", false, out.versionLabel, why)) return false;
    if (!readInt(j, "updatedAtMs", out.updatedAtMs, why)) return false;
    if (!out.selection.empty() && out.selection != "auto" && out.selection != "explicit") {
        why = "\"selection\" is not auto or explicit";
        return false;
    }
    return pinKeyValid(out, why);
}

bool readPinsArray(const nlohmann::json& stored, std::vector<DirectPlayPin>& out,
                   std::string& why) {
    if (!stored.is_array()) {
        why = "\"pins\" is not an array";
        return false;
    }
    out.clear();
    for (const auto& j : stored) {
        DirectPlayPin pin;
        if (!readPin(j, pin, why)) return false;
        if (findPinIn(out, pin.scopeKey, pin.itemId, pin.editionId, pin.representationId) !=
            nullptr) {
            why = "duplicate pin for one scope, item, edition and representation";
            return false;
        }
        out.push_back(std::move(pin));
    }
    return true;
}

bool readPreferencesArray(const nlohmann::json& stored,
                          std::vector<TrackPreference>& out, std::string& why) {
    if (!stored.is_array()) {
        why = "\"preferences\" is not an array";
        return false;
    }
    out.clear();
    for (const auto& j : stored) {
        TrackPreference preference;
        if (!readPreference(j, preference, why)) return false;
        if (findPreferenceIn(out, preference.profileScope, preference.mediaId,
                             preference.sourceId, preference.kind)) {
            why = "duplicate preference for one profile, edition and kind";
            return false;
        }
        out.push_back(std::move(preference));
    }
    return true;
}

// Strict on purpose: a structurally invalid library document is reported,
// never loaded as partial state. Embedded preferences are legacy migration
// input only and are parsed separately; they can never block links/progress.
bool readEntries(const nlohmann::json& doc, std::vector<LibraryEntry>& out, std::string& why) {
    if (!doc.is_object()) {
        why = "document is not an object";
        return false;
    }
    if (const auto version = doc.find("version"); version == doc.end() || !version->is_number_integer()) {
        why = "missing schema version";
        return false;
    } else if (version->get<int64_t>() != kSchemaVersion) {
        why = "unsupported schema version " + std::to_string(version->get<int64_t>());
        return false;
    }
    const auto entries = doc.find("entries");
    if (entries == doc.end() || !entries->is_array()) {
        why = "\"entries\" is not an array";
        return false;
    }
    for (const auto& j : *entries) {
        LibraryEntry entry;
        if (!readEntry(j, entry, why)) return false;
        if (findEntry(out, entry.id)) {
            why = "duplicate id \"" + entry.id + "\"";
            return false;
        }
        out.push_back(std::move(entry));
    }
    return true;
}

} // namespace

std::string mediaIdentity(const std::string& sourceUri, const std::string& networkId) {
    if (sourceUri.empty()) return networkId;
    const auto schemeEnd = sourceUri.find("://");
    const bool network = schemeEnd != std::string::npos &&
                         sourceUri.compare(0, schemeEnd, "file") != 0;
    if (network) return networkId;

    std::string path = sourceUri;
    if (path.rfind("file://", 0) == 0) path = path.substr(7);
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return networkId;
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::canonical(path, ec);
    if (ec) return networkId;
    return "file:" + canonical.string() + ":" + std::to_string(static_cast<int64_t>(st.st_size)) +
           ":" + std::to_string(static_cast<int64_t>(st.st_mtim.tv_sec)) + "." +
           std::to_string(static_cast<int64_t>(st.st_mtim.tv_nsec));
}

bool LibraryStore::load(const std::string& path, std::string& error) {
    entries_.clear();
    preferences_.clear();
    pins_.clear();
    needsReset_ = false;
    preferencesNeedsReset_ = false;
    pinsNeedsReset_ = false;
    preferencesStatus_ = StoreStatus::Absent;
    pinsStatus_ = StoreStatus::Absent;
    legacyPreferencesUnmigrated_ = false;
    error.clear();
    const StoreRead read = readJsonStore(path);
    status_ = read.status;
    if (read.status == StoreStatus::Absent) return true; // absent = empty library
    if (read.status != StoreStatus::Ok) {
        needsReset_ = true;
        error = read.error;
        return false;
    }
    std::string why;
    if (!readEntries(read.document, entries_, why)) {
        entries_.clear();
        needsReset_ = true;
        status_ = StoreStatus::UnsupportedSchema;
        error = path + ": invalid library document: " + why;
        return false;
    }
    // Legacy embedded preferences (written by the pre-sidecar build) are
    // migration input only. A malformed embedded block never makes healthy
    // links/progress unreadable and is simply not migrated.
    const auto embedded = read.document.find("preferences");
    if (embedded != read.document.end() && !embedded->is_null()) {
        std::vector<TrackPreference> migrated;
        std::string ignored;
        if (readPreferencesArray(*embedded, migrated, ignored) && !migrated.empty()) {
            preferences_ = std::move(migrated);
            legacyPreferencesUnmigrated_ = true;
        }
    }
    // A repaired entry is reported, not hidden: the file on disk still holds the
    // impossible record until the next successful save rewrites it.
    for (const LibraryEntry& e : entries_)
        if (e.repaired) { status_ = StoreStatus::Repaired; break; }
    return true;
}

bool LibraryStore::loadPreferences(const std::string& path, std::string& error) {
    error.clear();
    const StoreRead read = readJsonStore(path);
    preferencesStatus_ = read.status;
    if (read.status == StoreStatus::Absent) {
        // Keep any embedded legacy preferences loaded by load() as migration
        // input; the worker adopts them only after saving this sidecar.
        return true;
    }
    if (read.status != StoreStatus::Ok) {
        preferences_.clear();
        preferencesNeedsReset_ = true;
        legacyPreferencesUnmigrated_ = false;
        error = read.error;
        return false;
    }
    std::string why;
    const auto& doc = read.document;
    if (!doc.is_object()) {
        why = "preferences document is not an object";
    } else if (const auto version = doc.find("version");
               version == doc.end() || !version->is_number_integer()) {
        why = "missing preferences schema version";
    } else if (version->get<int64_t>() != kSchemaVersion) {
        why = "unsupported preferences schema version " +
              std::to_string(version->get<int64_t>());
    } else if (const auto stored = doc.find("preferences");
               stored == doc.end() || !stored->is_array()) {
        why = "\"preferences\" is not an array";
    } else if (!readPreferencesArray(doc.at("preferences"), preferences_, why)) {
        // readPreferencesArray filled why and may have partially filled us.
        preferences_.clear();
    }
    if (!why.empty()) {
        preferences_.clear();
        preferencesNeedsReset_ = true;
        legacyPreferencesUnmigrated_ = false;
        preferencesStatus_ = StoreStatus::UnsupportedSchema;
        error = path + ": invalid preferences document: " + why;
        return false;
    }
    legacyPreferencesUnmigrated_ = false;
    preferencesStatus_ = StoreStatus::Ok;
    return true;
}

bool LibraryStore::savePreferences(const std::string& path, std::string& error) {
    error.clear();
    if (preferencesNeedsReset_) {
        error = path +
                ": refusing to save over a preferences store that could not be read (reset it first)";
        return false;
    }
    nlohmann::json doc;
    doc["version"] = kSchemaVersion;
    doc["preferences"] = preferencesArrayJson(preferences_);
    const StoreWrite write = writeJsonStoreAtomic(path, doc);
    if (write.status != StoreStatus::Ok) {
        error = write.error;
        preferencesStatus_ = write.status;
        return false;
    }
    preferencesStatus_ = StoreStatus::Ok;
    legacyPreferencesUnmigrated_ = false;
    return true;
}

void LibraryStore::replacePreferences(std::vector<TrackPreference> preferences) {
    preferences_ = std::move(preferences);
    preferencesStatus_ = StoreStatus::Ok;
    legacyPreferencesUnmigrated_ = false;
}

bool LibraryStore::loadPins(const std::string& path, std::string& error) {
    error.clear();
    const StoreRead read = readJsonStore(path);
    pinsStatus_ = read.status;
    if (read.status == StoreStatus::Absent) {
        pins_.clear();
        pinsNeedsReset_ = false;
        return true;
    }
    if (read.status != StoreStatus::Ok) {
        pins_.clear();
        pinsNeedsReset_ = true;
        error = read.error;
        return false;
    }
    std::string why;
    const auto& doc = read.document;
    if (!doc.is_object()) {
        why = "pins document is not an object";
    } else if (!pinJsonPrivate(doc, why)) {
        // Forbidden provider capability fields are refused even at top level.
    } else if (const auto version = doc.find("version");
               version == doc.end() || !version->is_number_integer()) {
        why = "missing pins schema version";
    } else if (version->get<int64_t>() != kSchemaVersion) {
        why = "unsupported pins schema version " + std::to_string(version->get<int64_t>());
    } else if (const auto stored = doc.find("pins");
               stored == doc.end() || !stored->is_array()) {
        why = "\"pins\" is not an array";
    } else if (!readPinsArray(doc.at("pins"), pins_, why)) {
        pins_.clear();
    }
    if (!why.empty()) {
        pins_.clear();
        pinsNeedsReset_ = true;
        pinsStatus_ = StoreStatus::UnsupportedSchema;
        error = path + ": invalid pins document: " + why;
        return false;
    }
    pinsNeedsReset_ = false;
    pinsStatus_ = StoreStatus::Ok;
    return true;
}

bool LibraryStore::savePins(const std::string& path, std::string& error) {
    error.clear();
    if (pinsNeedsReset_) {
        error = path + ": refusing to save over a pins store that could not be read (reset it first)";
        return false;
    }
    for (const DirectPlayPin& pin : pins_) {
        std::string why;
        if (!pinKeyValid(pin, why)) {
            error = path + ": refusing to save invalid pin: " + why;
            return false;
        }
    }
    nlohmann::json doc;
    doc["version"] = kSchemaVersion;
    doc["pins"] = pinsArrayJson(pins_);
    const StoreWrite write = writeJsonStoreAtomic(path, doc);
    if (write.status != StoreStatus::Ok) {
        error = write.error;
        pinsStatus_ = write.status;
        return false;
    }
    pinsStatus_ = StoreStatus::Ok;
    return true;
}

void LibraryStore::resetPins() {
    pins_.clear();
    pinsStatus_ = StoreStatus::Absent;
    pinsNeedsReset_ = false;
}

void LibraryStore::replacePins(std::vector<DirectPlayPin> pins) {
    pins_ = std::move(pins);
    pinsStatus_ = StoreStatus::Ok;
}

bool LibraryStore::recordPin(const DirectPlayPin& pin) {
    std::string why;
    if (!pinKeyValid(pin, why)) return false;
    for (DirectPlayPin& existing : pins_) {
        if (existing.scopeKey == pin.scopeKey && existing.itemId == pin.itemId &&
            existing.editionId == pin.editionId &&
            existing.representationId == pin.representationId) {
            existing = pin;
            return true;
        }
    }
    pins_.push_back(pin);
    return true;
}

const DirectPlayPin* LibraryStore::findPin(const std::string& scopeKey, const std::string& itemId,
                                           const std::string& editionId,
                                           const std::string& representationId) const {
    const DirectPlayPin* best = nullptr;
    for (const DirectPlayPin& p : pins_) {
        if (p.scopeKey != scopeKey || p.itemId != itemId) continue;
        if (!editionId.empty() && p.editionId != editionId) continue;
        if (!representationId.empty() && p.representationId != representationId) continue;
        if (best == nullptr || p.updatedAtMs >= best->updatedAtMs) best = &p;
    }
    return best;
}

const DirectPlayPin* LibraryStore::findPinByIdentityKey(const std::string& identityKey) const {
    for (const DirectPlayPin& p : pins_)
        if (p.identityKey() == identityKey) return &p;
    return nullptr;
}

bool LibraryStore::save(const std::string& path, std::string& error) {
    error.clear();
    if (needsReset_) {
        error = path + ": refusing to save over a store that could not be read (reset it first)";
        return false;
    }
    using nlohmann::json;
    json doc;
    doc["version"] = kSchemaVersion;
    doc["entries"] = json::array();
    for (const LibraryEntry& e : entries_) {
        doc["entries"].push_back({{"id", e.id},
                                  {"title", e.title},
                                  {"sourceUri", e.sourceUri},
                                  {"sourceId", e.sourceId},
                                  {"identityStrength", identityStrengthName(e.identityStrength)},
                                  {"positionNs", e.positionNs},
                                  {"durationNs", e.durationNs},
                                  {"watched", e.watched},
                                  {"updatedAtMs", e.updatedAtMs}});
    }
    // Normal files carry links/progress only. If a legacy embedded preference
    // block was loaded but not yet migrated to its sidecar, keep it through
    // this library write rather than silently dropping it.
    if (legacyPreferencesUnmigrated_)
        doc["preferences"] = preferencesArrayJson(preferences_);
    const StoreWrite write = writeJsonStoreAtomic(path, doc);
    if (write.status != StoreStatus::Ok) {
        error = write.error;
        return false;
    }
    status_ = StoreStatus::Ok;
    return true;
}

void LibraryStore::resetPreferences() {
    preferences_.clear();
    preferencesStatus_ = StoreStatus::Absent;
    preferencesNeedsReset_ = false;
    legacyPreferencesUnmigrated_ = false;
}

void LibraryStore::resetEntries() {
    entries_.clear();
    status_ = StoreStatus::Absent;
    needsReset_ = false;
}

void LibraryStore::reset() {
    entries_.clear();
    preferences_.clear();
    pins_.clear();
    status_ = StoreStatus::Absent;
    preferencesStatus_ = StoreStatus::Absent;
    pinsStatus_ = StoreStatus::Absent;
    needsReset_ = false;
    preferencesNeedsReset_ = false;
    pinsNeedsReset_ = false;
    legacyPreferencesUnmigrated_ = false;
}

bool LibraryStore::recordPreference(const TrackPreference& preference) {
    std::string why;
    if (!preferenceKeyValid(preference, why)) return false;
    for (TrackPreference& existing : preferences_) {
        if (existing.profileScope == preference.profileScope &&
            existing.mediaId == preference.mediaId && existing.sourceId == preference.sourceId &&
            existing.kind == preference.kind) {
            existing = preference;
            return true;
        }
    }
    preferences_.push_back(preference);
    return true;
}

const TrackPreference* LibraryStore::findPreference(const std::string& mediaId,
                                                    const std::string& sourceId,
                                                    TrackKind kind,
                                                    const std::string& profileScope) const {
    for (const TrackPreference& preference : preferences_)
        if (preference.profileScope == profileScope && preference.mediaId == mediaId &&
            preference.sourceId == sourceId && preference.kind == kind)
            return &preference;
    return nullptr;
}

void LibraryStore::recordProgress(const std::string& id, const std::string& title,
                                  const std::string& sourceUri, IdentityStrength identityStrength,
                                  int64_t positionNs, int64_t durationNs, int64_t nowMs,
                                  const std::string& sourceId) {
    LibraryEntry* e = findEntry(entries_, id);
    const bool observed = positionNs >= 0;
    if (!observed && e) return; // unobserved position never overwrites a resume point
    const bool durationKnown = durationNs > 0;
    const int64_t effectiveDuration = durationKnown ? durationNs : (e ? e->durationNs : 0);
    int64_t position = observed ? positionNs : 0;
    // Two different situations, two rules:
    //  - an unfinished item carries a timeline that a later sample continues,
    //    so a duration observed earlier still bounds it;
    //  - a completed item's duration belongs to that finished viewing, so
    //    progress from a new attempt is not clamped to it (that would move a
    //    real position to the end of the old file and hide the replay).
    const bool replayingCompleted = e != nullptr && e->watched;
    if (durationKnown) {
        position = std::min(position, effectiveDuration);
    } else if (e != nullptr && !replayingCompleted && e->durationNs > 0) {
        position = std::min(position, e->durationNs);
    }
    if (!e) {
        entries_.push_back(LibraryEntry{id, title, sourceUri, sourceId, identityStrength, position,
                                        std::max<int64_t>(0, effectiveDuration), false, nowMs});
        return;
    }
    // The saved link this progress came from, when it was observed: an empty id
    // never erases the link an earlier write recorded.
    if (!sourceId.empty()) e->sourceId = sourceId;
    e->title = title.empty() ? e->title : title;
    e->sourceUri = sourceUri.empty() ? e->sourceUri : sourceUri;
    e->identityStrength = identityStrength;
    e->positionNs = position;
    if (durationNs > 0) {
        e->durationNs = durationNs;
    } else if (replayingCompleted && e->durationNs > 0 && position > e->durationNs) {
        // A completed viewing's duration belongs to that viewing. Keeping it as
        // the bound for a replay with no duration of its own produces a record
        // (position > duration) that the reader refuses - which would make the
        // whole library unreadable at the next start. Drop the stale bound; the
        // completion stays recorded until a new one replaces it.
        e->durationNs = 0;
    }
    // A verified progress sample from a new attempt re-opens a watched item:
    // below the end of a known duration, or at all when this attempt has no
    // duration to compare against. A completion is still what retires it, and a
    // weak sample never touches that state in either direction.
    if (identityStrength == IdentityStrength::Verified &&
        e->watched && (!durationKnown || replayingCompleted || e->durationNs <= 0 ||
                       position < e->durationNs))
        e->watched = false;
    e->updatedAtMs = nowMs;
}

void LibraryStore::recordCompletion(const std::string& id, const std::string& title,
                                    const std::string& sourceUri, int64_t durationNs,
                                    int64_t nowMs, const std::string& sourceId) {
    LibraryEntry* e = findEntry(entries_, id);
    const int64_t duration = durationNs > 0 ? durationNs : (e ? e->durationNs : 0);
    if (!e) {
        const int64_t clamped = std::max<int64_t>(0, duration);
        entries_.push_back(LibraryEntry{id, title, sourceUri, sourceId,
                                        IdentityStrength::Verified, clamped, clamped, true,
                                        nowMs});
        return;
    }
    e->title = title.empty() ? e->title : title;
    e->sourceUri = sourceUri.empty() ? e->sourceUri : sourceUri;
    if (!sourceId.empty()) e->sourceId = sourceId;
    e->durationNs = duration;
    e->watched = true;
    e->positionNs = duration;
    e->updatedAtMs = nowMs;
}

const LibraryEntry* LibraryStore::find(const std::string& id) const {
    for (const LibraryEntry& e : entries_)
        if (e.id == id) return &e;
    return nullptr;
}

std::optional<Checkpoint> LibraryStore::checkpoint(const std::string& id) const {
    const LibraryEntry* e = find(id);
    if (!e || e->watched || e->positionNs <= 0) return std::nullopt;
    return Checkpoint{e->positionNs, e->durationNs};
}

std::vector<LibraryEntry> LibraryStore::recent(std::size_t limit) const {
    std::vector<LibraryEntry> out;
    for (const LibraryEntry& e : entries_)
        if (!e.watched) out.push_back(e);
    std::sort(out.begin(), out.end(), [](const LibraryEntry& a, const LibraryEntry& b) {
        return a.updatedAtMs > b.updatedAtMs;
    });
    if (out.size() > limit) out.resize(limit);
    return out;
}

} // namespace media
