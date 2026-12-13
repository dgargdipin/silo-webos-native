#include "media/media_source.hpp"

#include <filesystem>
#include <unistd.h>

namespace media {

SourceType SourceResolver::classify(std::string_view uri) {
    const auto schemeEnd = uri.find("://");
    if (schemeEnd == std::string_view::npos) return SourceType::LocalFile; // bare path
    const std::string_view scheme = uri.substr(0, schemeEnd);
    if (scheme == "http" || scheme == "https") return SourceType::Http;
    if (scheme == "ether") return SourceType::Ether;
    if (scheme == "file") return SourceType::LocalFile;
    // smb/dlna/nfs/ftp are deliberately not resolvable yet: report them as
    // Ether-like "other source" so callers see unsupported, not a fake local
    // file. supported() is the authority.
    return SourceType::Ether;
}

bool SourceResolver::supported(SourceType type) {
    // Ether requires the optional client; SMB/DLNA are later milestones.
    return type == SourceType::LocalFile || type == SourceType::Http;
}

const char* SourceResolver::typeName(SourceType type) {
    switch (type) {
        case SourceType::LocalFile: return "local";
        case SourceType::Http: return "http";
        case SourceType::Ether: return "ether";
    }
    return "unknown";
}

MediaSource SourceResolver::probe(const std::string& uri) {
    MediaSource src;
    src.uri = uri;
    src.type = classify(uri);
    if (src.type == SourceType::LocalFile) {
        std::string path = uri;
        if (path.rfind("file://", 0) == 0) path = path.substr(7);
        std::error_code ec;
        const bool regular = std::filesystem::is_regular_file(path, ec);
        src.available = regular && access(path.c_str(), R_OK) == 0;
    } else if (src.type == SourceType::Http) {
        // Well-formed enough to try; the open reports real network errors.
        const auto schemeEnd = uri.find("://");
        src.available = schemeEnd != std::string::npos &&
                        uri.size() > schemeEnd + 3 && uri[schemeEnd + 3] != '/';
    }
    return src;
}

std::optional<MediaSource> SourceResolver::resolve(const MediaItem& item) {
    for (const MediaSource& src : item.sources)
        if (supported(src.type) && src.available) return src;
    return std::nullopt;
}

} // namespace media
