#include "player/subtitle_sidecar.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace player {
namespace {

// "00:01:02,500" -> milliseconds. A timestamp the format cannot represent is a
// malformed document, never a cue at time zero.
bool parseTimestamp(const std::string& text, int64_t& outMs) {
    int h = 0, m = 0, s = 0, ms = 0;
    // Both ',' and '.' appear as the millisecond separator in real files.
    if (std::sscanf(text.c_str(), "%d:%d:%d,%d", &h, &m, &s, &ms) != 4 &&
        std::sscanf(text.c_str(), "%d:%d:%d.%d", &h, &m, &s, &ms) != 4)
        return false;
    if (h < 0 || m < 0 || s < 0 || ms < 0 || m > 59 || s > 59 || ms > 999) return false;
    outMs = ((int64_t)h * 3600 + (int64_t)m * 60 + s) * 1000 + ms;
    return true;
}

std::string trim(const std::string& value) {
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    const size_t end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

// SRT cue text -> ASS dialogue text, so libass renders the file with the same
// styling path as an embedded track. A newline would end the event, and a brace
// would be read as an override tag (ASS has no escape for one), so both are
// converted; the three common inline tags become override tags.
std::string toAssText(const std::string& text) {
    struct Tag {
        const char* from;
        const char* to;
    };
    static constexpr Tag kTags[] = {{"<i>", "{\\i1}"},  {"</i>", "{\\i0}"}, {"<b>", "{\\b1}"},
                                    {"</b>", "{\\b0}"}, {"<u>", "{\\u1}"}, {"</u>", "{\\u0}"}};
    std::string out;
    out.reserve(text.size() + 8);
    for (size_t i = 0; i < text.size();) {
        bool replaced = false;
        for (const Tag& tag : kTags) {
            const size_t length = std::strlen(tag.from);
            if (text.compare(i, length, tag.from) == 0) {
                out += tag.to;
                i += length;
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const char c = text[i++];
        if (c == '\r') continue;
        if (c == '\n') {
            out += "\\N";
            continue;
        }
        if (c == '{') {
            out += '(';
            continue;
        }
        if (c == '}') {
            out += ')';
            continue;
        }
        out += c;
    }
    return out;
}

} // namespace

std::optional<std::string> findSubtitleSidecar(const std::string& mediaPath) {
    if (mediaPath.empty()) return std::nullopt;
    std::error_code ec;
    const std::filesystem::path media(mediaPath);
    for (const char* extension : {".srt", ".SRT"}) {
        std::filesystem::path candidate = media;
        candidate.replace_extension(extension);
        if (candidate == media) continue;
        if (std::filesystem::exists(candidate, ec) && !ec) return candidate.string();
    }
    return std::nullopt;
}

bool parseSrt(const std::string& text, const std::string& path, SubtitleSidecar& out,
              SubtitleError& error, std::string& detail, const SidecarLimits& limits) {
    out = SubtitleSidecar{};
    out.path = path;
    error = SubtitleError::None;
    detail.clear();
    if (text.size() > limits.maxFileBytes) {
        error = SubtitleError::Oversized;
        detail = "subtitle file is " + std::to_string(text.size()) + " bytes";
        return false;
    }
    std::istringstream stream(text);
    std::string line;
    int readOrder = 0;
    // Blocks: [optional index] / start --> end / one or more text lines.
    while (std::getline(stream, line)) {
        const std::string heading = trim(line);
        if (heading.empty()) continue;
        if (heading.rfind("WEBVTT", 0) == 0) continue;
        size_t arrow = heading.find("-->");
        if (arrow == std::string::npos) {
            // Not a timing line: either a cue index or leftover text. A cue
            // index is a bare number; anything else before a timing line means
            // the document does not start where it says it does.
            bool digits = !heading.empty();
            for (const char c : heading)
                if (c < '0' || c > '9') digits = false;
            if (digits) continue;
            error = SubtitleError::Malformed;
            detail = "unexpected line outside a cue: " + heading.substr(0, 40);
            return false;
        }
        int64_t startMs = 0, endMs = 0;
        if (!parseTimestamp(trim(heading.substr(0, arrow)), startMs) ||
            !parseTimestamp(trim(heading.substr(arrow + 3)), endMs)) {
            error = SubtitleError::Malformed;
            detail = "unparsable cue timing: " + heading.substr(0, 60);
            return false;
        }
        if (endMs <= startMs) {
            error = SubtitleError::Malformed;
            detail = "cue ends before it starts: " + heading.substr(0, 60);
            return false;
        }
        std::string body;
        while (std::getline(stream, line)) {
            const std::string row = trim(line);
            if (row.empty()) break;
            if (!body.empty()) body += "\n";
            body += row;
        }
        if (body.empty()) continue; // an empty cue draws nothing
        SubtitleTextChunk chunk;
        // ass_process_chunk format: ReadOrder,Layer,Style,Name,MarginL,MarginR,
        // MarginV,Effect,Text.
        chunk.ass = std::to_string(readOrder++) + ",0,Default,,0,0,0,," + toAssText(body);
        chunk.startMs = startMs;
        chunk.durationMs = endMs - startMs;
        out.cues.push_back(std::move(chunk));
        if (out.cues.size() > limits.maxCues) {
            error = SubtitleError::Oversized;
            detail = "subtitle file has more than " + std::to_string(limits.maxCues) + " cues";
            return false;
        }
    }
    if (out.cues.empty()) {
        error = SubtitleError::Malformed;
        detail = "no cue could be read";
        return false;
    }
    return true;
}

bool loadSrtSidecar(const std::string& path, SubtitleSidecar& out, SubtitleError& error,
                    std::string& detail, const SidecarLimits& limits) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        error = SubtitleError::Malformed;
        detail = "subtitle file cannot be read: " + path;
        return false;
    }
    if (size > limits.maxFileBytes) {
        error = SubtitleError::Oversized;
        detail = "subtitle file is " + std::to_string(size) + " bytes";
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = SubtitleError::Malformed;
        detail = "subtitle file cannot be opened: " + path;
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return parseSrt(text, path, out, error, detail, limits);
}

} // namespace player
