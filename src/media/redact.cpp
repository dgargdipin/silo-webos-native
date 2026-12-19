#include "media/redact.hpp"

#include <cctype>

namespace media {
namespace {

bool isSchemeChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.';
}

// Characters that cannot appear in a URI (RFC 3986) and therefore end one in
// surrounding prose. Parentheses, brackets and the other sub-delims CAN appear
// in a path, so a title like "Movie.(2025).mkv?sig=..." stays one URI and its
// query is redacted instead of being split off and leaked verbatim.
bool isUriDelimiter(char c) {
    switch (c) {
        case ' ': case '\t': case '\n': case '\r': case '\v': case '\f':
        case '"': case '<': case '>': case '{': case '}': case '`':
            return true;
        default:
            return false;
    }
}

// Keeps parameter names, replaces every value: "?token=x&sig=y" -> "?token=***&sig=***".
std::string redactQuery(std::string_view query) {
    std::string out;
    std::size_t start = 0;
    while (start <= query.size()) {
        const auto amp = query.find('&', start);
        const std::string_view param = query.substr(start, amp == std::string_view::npos ? std::string_view::npos : amp - start);
        const auto eq = param.find('=');
        if (eq == std::string_view::npos) {
            out.append(param);
        } else {
            out.append(param.substr(0, eq + 1));
            out.append("***");
        }
        if (amp == std::string_view::npos) break;
        out.push_back('&');
        start = amp + 1;
    }
    return out;
}

} // namespace

std::string redactUri(std::string_view uri) {
    std::string out;
    std::string_view rest = uri;
    if (const auto schemeEnd = uri.find("://"); schemeEnd != std::string_view::npos) {
        out.append(uri.substr(0, schemeEnd + 3));
        rest = uri.substr(schemeEnd + 3);
    }

    const auto authorityEnd = rest.find_first_of("/?#");
    std::string_view authority = rest.substr(0, authorityEnd);
    const std::string_view tail =
        authorityEnd == std::string_view::npos ? std::string_view{} : rest.substr(authorityEnd);
    if (const auto at = authority.rfind('@'); at != std::string_view::npos)
        authority = authority.substr(at + 1); // drop userinfo entirely
    out.append(authority);

    const auto queryStart = tail.find('?');
    auto path = tail.substr(0, queryStart);
    while (!path.empty()) {
        const auto slash = path.find('/');
        const auto segment = path.substr(0,slash);
        if (segment.starts_with("bcdn_token=") || segment.starts_with("hdnts=") ||
            segment.starts_with("hdnea=")) out += "***";
        else out.append(segment);
        if (slash == path.npos) break;
        out += '/';
        path.remove_prefix(slash+1);
    }
    if (queryStart == std::string_view::npos) return out;

    std::string_view remainder = tail.substr(queryStart + 1);
    const auto fragmentStart = remainder.find('#');
    const std::string_view query =
        remainder.substr(0, fragmentStart == std::string_view::npos ? std::string_view::npos : fragmentStart);
    out.push_back('?');
    out.append(redactQuery(query));
    if (fragmentStart != std::string_view::npos) out.append(remainder.substr(fragmentStart));
    return out;
}


// Free-form diagnostics may embed `token=...`, `sig=...`, `renewal_handle=...`
// outside a URI. Mask credential-like assignments while preserving the key.
std::string redactAssignments(std::string text) {
    static const char* const kKeys[] = {
        "token", "access_token", "bearer_token", "sig", "signature",
        "renewal_handle", "authorization", "strong_etag",
    };
    for (const char* key : kKeys) {
        const std::string needle = std::string(key) + "=";
        std::size_t at = 0;
        while ((at = text.find(needle, at)) != std::string::npos) {
            const bool boundary = at == 0 ||
                                  !(std::isalnum(static_cast<unsigned char>(text[at - 1])) ||
                                    text[at - 1] == '_');
            if (!boundary) {
                at += needle.size();
                continue;
            }
            std::size_t valueEnd = at + needle.size();
            while (valueEnd < text.size() && text[valueEnd] != ' ' &&
                   text[valueEnd] != '\t' && text[valueEnd] != '\r' &&
                   text[valueEnd] != '\n' && text[valueEnd] != ',' &&
                   text[valueEnd] != ')' && text[valueEnd] != ';')
                ++valueEnd;
            if (valueEnd > at + needle.size() && text.compare(at + needle.size(), 3, "***") != 0) {
                text.replace(at + needle.size(), valueEnd - (at + needle.size()), "***");
            }
            at += needle.size() + 3;
        }
    }
    return text;
}

std::string redactText(std::string_view text) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto scheme = text.find("://", i);
        if (scheme == std::string_view::npos) {
            out.append(text.substr(i));
            break;
        }
        std::size_t begin = scheme;
        while (begin > i && isSchemeChar(text[begin - 1])) --begin;
        std::size_t end = scheme + 3;
        while (end < text.size() && !isUriDelimiter(text[end])) ++end;
        out.append(text.substr(i, begin - i));
        out.append(redactUri(text.substr(begin, end - begin)));
        i = end;
    }
    return redactAssignments(std::move(out));
}

} // namespace media
