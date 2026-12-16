#include "media/sources_model.hpp"

#include <algorithm>
#include <string>

#include <nlohmann/json.hpp>

#include "media/redact.hpp"
#include "player/artifact_hash.hpp"

namespace media {

std::string sourceIdFor(const std::string& uri) {
    if (uri.empty()) return {};
    const std::string hex = player::sha256Hex(uri.data(), uri.size());
    return "src-" + hex.substr(0, 24);
}
namespace {

constexpr int64_t kSchemaVersion = 1;

bool readSources(const nlohmann::json& doc, std::vector<std::string>& uris, int& selected,
                 std::string& why) {
    if (!doc.is_object()) {
        why = "document is not an object";
        return false;
    }
    const auto version = doc.find("version");
    if (version == doc.end() || !version->is_number_integer()) {
        why = "missing schema version";
        return false;
    }
    if (version->get<int64_t>() != kSchemaVersion) {
        why = "unsupported schema version " + std::to_string(version->get<int64_t>());
        return false;
    }
    const auto sources = doc.find("sources");
    if (sources == doc.end() || !sources->is_array()) {
        why = "\"sources\" is not an array";
        return false;
    }
    if (sources->size() > SourcesModel::kMaxSources) {
        why = "too many sources: " + std::to_string(sources->size()) + " > " +
              std::to_string(SourcesModel::kMaxSources);
        return false;
    }
    for (const auto& j : *sources) {
        if (!j.is_object()) {
            why = "source is not an object";
            return false;
        }
        const auto uri = j.find("uri");
        if (uri == j.end() || !uri->is_string() || uri->get<std::string>().empty()) {
            why = "source without a uri";
            return false;
        }
        const std::string value = uri->get<std::string>();
        if (std::find(uris.begin(), uris.end(), value) != uris.end()) {
            why = "duplicate source uri";
            return false;
        }
        uris.push_back(value);
    }
    const auto selectedIt = doc.find("selected");
    if (selectedIt != doc.end() && !selectedIt->is_null()) {
        if (!selectedIt->is_number_integer()) {
            why = "\"selected\" is not an integer";
            return false;
        }
        selected = static_cast<int>(selectedIt->get<int64_t>());
    }
    return true;
}

} // namespace

const char* sourceOutcomeName(SourceOutcome outcome) {
    switch (outcome) {
        case SourceOutcome::Rejected: return "rejected";
        case SourceOutcome::SessionOnly: return "session-only";
        case SourceOutcome::Applied: return "applied";
        case SourceOutcome::DurabilityUncertain: return "durability-uncertain";
    }
    return "unknown";
}

bool SourcesModel::load(const std::string& path, std::string& error) {
    sources_.clear();
    selected_ = -1;
    needsReset_ = false;
    error.clear();
    const StoreRead read = readJsonStore(path);
    status_ = read.status;
    if (read.status == StoreStatus::Absent) return true; // absent = no sources
    if (read.status != StoreStatus::Ok) {
        needsReset_ = true;
        error = read.error;
        return false;
    }
    std::vector<std::string> uris;
    int selected = -1;
    std::string why;
    if (!readSources(read.document, uris, selected, why)) {
        needsReset_ = true;
        status_ = StoreStatus::UnsupportedSchema;
        error = path + ": invalid sources document: " + why;
        return false;
    }
    for (const std::string& uri : uris) {
        MediaSource src = SourceResolver::probe(uri);
        // A file written before ids existed migrates to the id this build would
        // assign for the same link: no history is invented, and nothing is lost.
        src.sourceId = sourceIdFor(src.uri);
        sources_.push_back(src);
    }
    selected_ = selected;
    select(selected_);
    return true;
}

StoreWrite SourcesModel::save(const std::string& path) {
    if (needsReset_) {
        return {StoreStatus::WriteFailed,
                path + ": refusing to save over a store that could not be read (reset it first)"};
    }
    using nlohmann::json;
    json doc;
    doc["version"] = kSchemaVersion;
    doc["sources"] = json::array();
    for (const MediaSource& s : sources_) doc["sources"].push_back({{"uri", s.uri}});
    doc["selected"] = selected_;
    StoreWrite write = writeJsonStoreAtomic(path, doc);
    if (write.status == StoreStatus::Ok) status_ = StoreStatus::Ok;
    return write;
}

void SourcesModel::reset() {
    sources_.clear();
    selected_ = -1;
    status_ = StoreStatus::Absent;
    needsReset_ = false;
}

bool SourcesModel::add(const std::string& uri, std::string& error) {
    if (uri.empty()) {
        error = "empty source";
        return false;
    }
    // Compare the spelling the store would keep, not the one the viewer typed:
    // "HTTP://host/x" and "http://host/x" are the same source, and storing both
    // produces a list that its own loader rejects as duplicates.
    const std::string key = SourceResolver::normalizeScheme(uri);
    for (const MediaSource& s : sources_) {
        if (SourceResolver::normalizeScheme(s.uri) == key) {
            error = "source already added";
            return false;
        }
    }
    if (sources_.size() >= kMaxSources) {
        error = "source limit reached (" + std::to_string(kMaxSources) + ")";
        return false;
    }
    MediaSource src = SourceResolver::probe(uri);
    if (!SourceResolver::supported(src.type)) {
        error = std::string("unsupported source type: ") + SourceResolver::typeName(src.type);
        return false;
    }
    if (!src.available) {
        error = "source not available: " + redactUri(uri);
        return false;
    }
    src.sourceId = sourceIdFor(src.uri);
    sources_.push_back(src);
    if (selected_ < 0) selected_ = 0;
    return true;
}

bool SourcesModel::remove(const std::string& uri) {
    const std::string key = SourceResolver::normalizeScheme(uri);
    const auto it = std::find_if(sources_.begin(), sources_.end(), [&](const MediaSource& s) {
        return SourceResolver::normalizeScheme(s.uri) == key;
    });
    if (it == sources_.end()) return false;
    sources_.erase(it);
    select(selected_); // re-clamp after removal
    return true;
}

bool SourcesModel::removeById(const std::string& sourceId) {
    if (sourceId.empty()) return false;
    const auto it = std::find_if(sources_.begin(), sources_.end(), [&](const MediaSource& s) {
        const std::string id = s.sourceId.empty() ? sourceIdFor(s.uri) : s.sourceId;
        return id == sourceId;
    });
    if (it == sources_.end()) return false;
    sources_.erase(it);
    select(selected_); // re-clamp after removal
    return true;
}

const MediaSource* SourcesModel::selected() const {
    if (selected_ < 0 || selected_ >= (int)sources_.size()) return nullptr;
    return &sources_[selected_];
}

void SourcesModel::select(int index) {
    if (sources_.empty()) {
        selected_ = -1;
        return;
    }
    selected_ = std::clamp(index, 0, (int)sources_.size() - 1);
}

void SourcesModel::moveSelection(int delta) {
    if (sources_.empty()) return;
    select((selected_ < 0 ? 0 : selected_) + delta);
}

} // namespace media
