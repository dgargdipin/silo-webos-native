#include "media/media_source.hpp"

#include "media/redact.hpp"

#include <cctype>
#include <chrono>
#include <filesystem>
#include <system_error>
#include <unistd.h>

namespace media {
namespace {

std::string lowerAscii(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool hasScheme(std::string_view uri, std::string_view scheme) {
    return uri.size() >= scheme.size() + 3 && lowerAscii(uri.substr(0, scheme.size())) == scheme &&
           uri.substr(scheme.size(), 3) == "://";
}

std::string filePath(std::string_view uri) {
    return hasScheme(uri, "file") ? std::string(uri.substr(7)) : std::string(uri);
}

// Local identity is the canonical path plus size plus mtime, so two spellings
// of one file agree and an edited file does not.
std::string localIdentity(const std::string& path) {
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    if (ec) return {};
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) return {};
    const std::filesystem::file_time_type mtime = std::filesystem::last_write_time(path, ec);
    if (ec) return {};
    return canonical.string() + "|" + std::to_string(size) + "|" +
           std::to_string(mtime.time_since_epoch().count());
}

int64_t systemNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

std::string SourceResolver::normalizeScheme(std::string_view uri) {
    const auto schemeEnd = uri.find("://");
    if (schemeEnd == std::string_view::npos) return std::string(uri);
    std::string out(uri.substr(0, schemeEnd));
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    out.append(uri.substr(schemeEnd));
    return out;
}

SourceType SourceResolver::classify(std::string_view uri) {
    const auto schemeEnd = uri.find("://");
    if (schemeEnd == std::string_view::npos) return SourceType::LocalFile; // bare path
    const std::string scheme = lowerAscii(uri.substr(0, schemeEnd));
    if (scheme == "http" || scheme == "https") return SourceType::Http;
    if (scheme == "ether") return SourceType::Ether;
    if (scheme == "file") return SourceType::LocalFile;
    // smb/dlna/nfs/ftp are deliberate "other remote" schemes: known, still
    // unsupported. Anything else is rejected rather than probed as a path.
    if (scheme == "smb" || scheme == "dlna" || scheme == "nfs" || scheme == "ftp")
        return SourceType::Ether;
    return SourceType::Unknown;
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
        case SourceType::Unknown: return "unknown";
    }
    return "unknown";
}

const char* identityStrengthName(IdentityStrength strength) {
    switch (strength) {
        case IdentityStrength::Verified: return "verified";
        case IdentityStrength::Uncertain: return "uncertain";
        case IdentityStrength::Unknown: return "unknown";
    }
    return "unknown";
}

std::optional<IdentityStrength> parseIdentityStrength(std::string_view name) {
    if (name == "verified") return IdentityStrength::Verified;
    if (name == "uncertain") return IdentityStrength::Uncertain;
    if (name == "unknown") return IdentityStrength::Unknown;
    return std::nullopt;
}

MediaSource SourceResolver::probe(const std::string& uri) {
    MediaSource src;
    src.uri = normalizeScheme(uri);
    src.type = classify(uri);
    if (src.type == SourceType::LocalFile) {
        const std::string path = filePath(uri);
        std::error_code ec;
        const bool regular = std::filesystem::is_regular_file(path, ec);
        src.available = regular && access(path.c_str(), R_OK) == 0;
        if (src.available) src.resourceIdentity = localIdentity(path);
    } else if (src.type == SourceType::Http) {
        // Well-formed enough to try; the open reports real network errors.
        const auto schemeEnd = uri.find("://");
        src.available = schemeEnd != std::string::npos &&
                        uri.size() > schemeEnd + 3 && uri[schemeEnd + 3] != '/';
    }
    return src;
}

std::optional<ResolvedVersion> SourceResolver::resolveExact(const MediaItem& item,
                                                            std::string_view versionId,
                                                            std::string& error) {
    error.clear();
    if (versionId.empty()) {
        error = "no version requested for item '" + item.id + "'";
        return std::nullopt;
    }
    const MediaSource* requested = nullptr;
    for (const MediaSource& src : item.sources) {
        if (src.versionId != versionId) continue;
        if (requested) {
            error = "duplicate version '" + std::string(versionId) + "' in item '" + item.id + "'";
            return std::nullopt;
        }
        requested = &src;
    }
    if (!requested) {
        error = "version '" + std::string(versionId) + "' not found in item '" + item.id + "'";
        return std::nullopt;
    }

    const MediaSource probed = probe(requested->uri);
    const std::string redacted = redactUri(requested->uri);
    if (!supported(probed.type)) {
        error = "unsupported source type '" + std::string(typeName(probed.type)) +
                "' for version '" + std::string(versionId) + "': " + redacted;
        return std::nullopt;
    }
    if (requested->expiresAtNs != 0 && systemNowNs() >= requested->expiresAtNs) {
        error = "version '" + std::string(versionId) + "' has an expired resource: " + redacted;
        return std::nullopt;
    }
    if (!probed.available) {
        error = "version '" + std::string(versionId) + "' is not available: " + redacted;
        return std::nullopt;
    }

    ResolvedVersion resolved;
    resolved.itemId = item.id;
    resolved.versionId = std::string(versionId);
    resolved.source = probed;
    resolved.source.versionId = resolved.versionId;
    resolved.source.expiresAtNs = requested->expiresAtNs;
    return resolved;
}

} // namespace media
