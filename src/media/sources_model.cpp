#include "media/sources_model.hpp"

#include <algorithm>
#include <fstream>

#include <nlohmann/json.hpp>

namespace media {

bool SourcesModel::load(const std::string& path, std::string& error) {
    sources_.clear();
    selected_ = -1;
    std::ifstream in(path);
    if (!in) return true; // absent = no sources
    try {
        const nlohmann::json doc = nlohmann::json::parse(in);
        for (const auto& j : doc.at("sources")) {
            MediaSource src;
            src.uri = j.at("uri").get<std::string>();
            src.type = SourceResolver::classify(src.uri);
            src.available = SourceResolver::probe(src.uri).available;
            sources_.push_back(std::move(src));
        }
        selected_ = doc.value("selected", sources_.empty() ? -1 : 0);
        select(selected_);
    } catch (const std::exception& e) {
        sources_.clear();
        selected_ = -1;
        error = std::string("sources: corrupt file: ") + e.what();
        return false;
    }
    return true;
}

bool SourcesModel::save(const std::string& path, std::string& error) const {
    using nlohmann::json;
    json doc;
    doc["version"] = 1;
    doc["sources"] = json::array();
    for (const MediaSource& s : sources_) doc["sources"].push_back({{"uri", s.uri}});
    doc["selected"] = selected_;
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        error = "sources: cannot write " + path;
        return false;
    }
    out << doc.dump(2) << "\n";
    return out.good();
}

bool SourcesModel::add(const std::string& uri, std::string& error) {
    if (uri.empty()) {
        error = "empty source";
        return false;
    }
    for (const MediaSource& s : sources_) {
        if (s.uri == uri) {
            error = "source already added";
            return false;
        }
    }
    const MediaSource src = SourceResolver::probe(uri);
    if (!SourceResolver::supported(src.type)) {
        error = std::string("unsupported source type: ") + SourceResolver::typeName(src.type);
        return false;
    }
    if (!src.available) {
        error = "source not available: " + uri;
        return false;
    }
    sources_.push_back(src);
    if (selected_ < 0) selected_ = 0;
    return true;
}

bool SourcesModel::remove(const std::string& uri) {
    const auto it = std::find_if(sources_.begin(), sources_.end(),
                                [&](const MediaSource& s) { return s.uri == uri; });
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
