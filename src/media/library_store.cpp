#include "media/library_store.hpp"

#include <algorithm>
#include <fstream>

#include <nlohmann/json.hpp>

namespace media {
namespace {

LibraryEntry* findEntry(std::vector<LibraryEntry>& entries, const std::string& id) {
    for (LibraryEntry& e : entries)
        if (e.id == id) return &e;
    return nullptr;
}

} // namespace

bool LibraryStore::load(const std::string& path, std::string& error) {
    entries_.clear();
    std::ifstream in(path);
    if (!in) return true; // absent = empty library
    try {
        const nlohmann::json doc = nlohmann::json::parse(in);
        for (const auto& j : doc.at("entries")) {
            LibraryEntry e;
            e.id = j.at("id").get<std::string>();
            e.title = j.value("title", std::string());
            e.sourceUri = j.value("sourceUri", std::string());
            e.positionNs = j.value("positionNs", int64_t{0});
            e.durationNs = j.value("durationNs", int64_t{0});
            e.watched = j.value("watched", false);
            e.updatedAtMs = j.value("updatedAtMs", int64_t{0});
            entries_.push_back(std::move(e));
        }
    } catch (const std::exception& e) {
        entries_.clear();
        error = std::string("library store: corrupt file: ") + e.what();
        return false;
    }
    return true;
}

bool LibraryStore::save(const std::string& path, std::string& error) const {
    using nlohmann::json;
    json doc;
    doc["version"] = 1;
    doc["entries"] = json::array();
    for (const LibraryEntry& e : entries_) {
        doc["entries"].push_back({{"id", e.id},
                                  {"title", e.title},
                                  {"sourceUri", e.sourceUri},
                                  {"positionNs", e.positionNs},
                                  {"durationNs", e.durationNs},
                                  {"watched", e.watched},
                                  {"updatedAtMs", e.updatedAtMs}});
    }
    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        error = "library store: cannot write " + path;
        return false;
    }
    out << doc.dump(2) << "\n";
    if (!out.good()) {
        error = "library store: write failed";
        return false;
    }
    return true;
}

void LibraryStore::recordProgress(const std::string& id, const std::string& title,
                                  const std::string& sourceUri, int64_t positionNs,
                                  int64_t durationNs, int64_t nowMs) {
    positionNs = std::max<int64_t>(0, positionNs);
    if (durationNs > 0) positionNs = std::min(positionNs, durationNs);
    LibraryEntry* e = findEntry(entries_, id);
    if (!e) {
        entries_.push_back(LibraryEntry{id, title, sourceUri, positionNs, durationNs, false, nowMs});
        return;
    }
    e->title = title.empty() ? e->title : title;
    e->sourceUri = sourceUri.empty() ? e->sourceUri : sourceUri;
    e->positionNs = positionNs;
    if (durationNs > 0) e->durationNs = durationNs;
    // Progress below the end re-opens a watched item; an explicit
    // markWatched remains the only way to retire the resume point.
    if (e->watched && e->durationNs > 0 && positionNs < e->durationNs)
        e->watched = false;
    e->updatedAtMs = nowMs;
}

void LibraryStore::markWatched(const std::string& id, int64_t nowMs) {
    if (LibraryEntry* e = findEntry(entries_, id)) {
        e->watched = true;
        e->positionNs = e->durationNs;
        e->updatedAtMs = nowMs;
    }
}

const LibraryEntry* LibraryStore::find(const std::string& id) const {
    for (const LibraryEntry& e : entries_)
        if (e.id == id) return &e;
    return nullptr;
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
