#include "player/subtitle_sidecar.hpp"

#include <cctype>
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

bool iequalsPrefix(const std::string& text, size_t pos, const char* literal) {
    const size_t len = std::strlen(literal);
    if (pos + len > text.size()) return false;
    for (size_t i = 0; i < len; ++i) {
        const unsigned char a = static_cast<unsigned char>(text[pos + i]);
        const unsigned char b = static_cast<unsigned char>(literal[i]);
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

// Converts an HTML/CSS color value ("#RRGGBB", "#RGB", or common CSS name) to
// ASS PrimaryColour override syntax "{\c&HBBGGRR&}".
bool colorToAssOverride(const std::string& raw, std::string& out) {
    std::string c = trim(raw);
    if (c.size() >= 2 && ((c.front() == '"' && c.back() == '"') ||
                          (c.front() == '\'' && c.back() == '\''))) {
        c = trim(c.substr(1, c.size() - 2));
    }
    for (char& ch : c) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    auto hexVal = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
        return -1;
    };
    unsigned r = 0, g = 0, b = 0;
    if (c.size() == 7 && c[0] == '#') {
        const int r1 = hexVal(c[1]), r2 = hexVal(c[2]);
        const int g1 = hexVal(c[3]), g2 = hexVal(c[4]);
        const int b1 = hexVal(c[5]), b2 = hexVal(c[6]);
        if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return false;
        r = static_cast<unsigned>(r1 * 16 + r2);
        g = static_cast<unsigned>(g1 * 16 + g2);
        b = static_cast<unsigned>(b1 * 16 + b2);
    } else if (c.size() == 4 && c[0] == '#') {
        const int r1 = hexVal(c[1]), g1 = hexVal(c[2]), b1 = hexVal(c[3]);
        if (r1 < 0 || g1 < 0 || b1 < 0) return false;
        r = static_cast<unsigned>(r1 * 17);
        g = static_cast<unsigned>(g1 * 17);
        b = static_cast<unsigned>(b1 * 17);
    } else {
        struct Named { const char* name; unsigned r, g, b; };
        static constexpr Named kNamed[] = {
            {"white", 255, 255, 255},   {"yellow", 255, 255, 0},   {"cyan", 0, 255, 255},
            {"aqua", 0, 255, 255},      {"red", 255, 0, 0},        {"green", 0, 128, 0},
            {"lime", 0, 255, 0},        {"blue", 0, 0, 255},       {"magenta", 255, 0, 255},
            {"fuchsia", 255, 0, 255},   {"orange", 255, 165, 0},   {"gold", 255, 215, 0},
            {"silver", 192, 192, 192},  {"gray", 128, 128, 128},   {"grey", 128, 128, 128},
            {"black", 0, 0, 0},         {"pink", 255, 192, 203},   {"purple", 128, 0, 128},
        };
        bool found = false;
        for (const Named& n : kNamed) {
            if (c == n.name) {
                r = n.r; g = n.g; b = n.b;
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    char buf[24];
    std::snprintf(buf, sizeof(buf), "{\\c&H%02X%02X%02X&}", b, g, r);
    out = buf;
    return true;
}

// SRT cue text -> ASS dialogue text, so libass renders the file with the same
// styling path as an embedded track. Preserves ASS placement/style override
// blocks ({\an8}, {\pos(...)}, {\c&H...&}), converts inline HTML tags
// (<i>, <b>, <u>, <s>, <font color="...">, </font>) case-insensitively, and
// turns newlines into \N.
std::string toAssText(const std::string& text) {
    struct Tag {
        const char* from;
        const char* to;
    };
    static constexpr Tag kTags[] = {
        {"<i>", "{\\i1}"},  {"</i>", "{\\i0}"}, {"<b>", "{\\b1}"},  {"</b>", "{\\b0}"},
        {"<u>", "{\\u1}"},  {"</u>", "{\\u0}"}, {"<s>", "{\\s1}"},  {"</s>", "{\\s0}"},
        {"</font>", "{\\c}"},
    };
    std::string out;
    out.reserve(text.size() + 16);
    for (size_t i = 0; i < text.size();) {
        bool replaced = false;
        for (const Tag& tag : kTags) {
            if (iequalsPrefix(text, i, tag.from)) {
                out += tag.to;
                i += std::strlen(tag.from);
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        // <font color="..."> (and optional face/size attributes)
        if (iequalsPrefix(text, i, "<font")) {
            const size_t close = text.find('>', i + 5);
            if (close != std::string::npos) {
                const std::string attrs = text.substr(i + 5, close - (i + 5));
                std::string lowAttrs = attrs;
                for (char& ch : lowAttrs)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                const size_t cpos = lowAttrs.find("color");
                if (cpos != std::string::npos) {
                    const size_t eq = attrs.find('=', cpos + 5);
                    if (eq != std::string::npos) {
                        size_t vStart = eq + 1;
                        while (vStart < attrs.size() &&
                               (attrs[vStart] == ' ' || attrs[vStart] == '\t'))
                            ++vStart;
                        size_t vEnd = vStart;
                        if (vStart < attrs.size() &&
                            (attrs[vStart] == '"' || attrs[vStart] == '\'')) {
                            const char q = attrs[vStart];
                            vEnd = attrs.find(q, vStart + 1);
                            if (vEnd != std::string::npos) ++vEnd;
                            else vEnd = attrs.size();
                        } else {
                            while (vEnd < attrs.size() && attrs[vEnd] != ' ' &&
                                   attrs[vEnd] != '\t')
                                ++vEnd;
                        }
                        std::string overrideTag;
                        if (colorToAssOverride(attrs.substr(vStart, vEnd - vStart), overrideTag)) {
                            out += overrideTag;
                        }
                    }
                }
                i = close + 1;
                continue;
            }
        }
        // Preserve valid ASS override tag blocks like {\an8}, {\pos(x,y)}, {\i1}.
        if (text[i] == '{' && i + 1 < text.size() && text[i + 1] == '\\') {
            const size_t close = text.find('}', i + 2);
            if (close != std::string::npos &&
                text.find('\n', i + 2) > close && text.find('{', i + 2) > close) {
                out.append(text, i, close - i + 1);
                i = close + 1;
                continue;
            }
        }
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
